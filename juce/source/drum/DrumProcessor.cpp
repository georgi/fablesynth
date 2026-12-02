#include "../seq/AutomationCodec.h"
#include "DrumProcessor.h"
#include "DrumEditor.h"
#include "dsp/DrumPatches.h"
#include "dsp/DrumTables.h"
#include "dsp/SampledTables.gen.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

using namespace fable;

namespace {

juce::String encodeDrumRhythm(const DrumRhythm& rhythm) {
    juce::StringArray lanes;
    for (const auto& lane : rhythm.lanes) {
        lanes.add(juce::String(lane.enabled ? 1 : 0) + ","
            + juce::String(lane.sourceBar) + ","
            + juce::String(lane.steps) + ","
            + juce::String(lane.rotation) + ","
            + juce::String(lane.mode == DrumRhythmMode::fit ? 1 : 0) + ","
            + juce::String(lane.cycleBeats));
        if (lane.micro) {
            auto& encoded = lanes.getReference(lanes.size() - 1);
            encoded += "," + juce::String(lane.delayMs);
            for (int value : lane.stepDelayMs) encoded += "," + juce::String(value);
        }
    }
    return lanes.joinIntoString(";");
}

bool decodeDrumRhythm(const juce::String& encoded, int version, DrumRhythm& out) {
    if (version != (int)DR_RHYTHM_VERSION) return false;
    juce::StringArray lanes;
    lanes.addTokens(encoded, ";", "");
    if (lanes.size() != DR_RHYTHM_LANES) return false;
    DrumRhythm candidate;
    candidate.v = (std::uint32_t)version;
    for (int i = 0; i < DR_RHYTHM_LANES; ++i) {
        juce::StringArray fields;
        fields.addTokens(lanes[i], ",", "");
        if (fields.size() != 6 && fields.size() != 263) return false;
        auto& lane = candidate.lanes[(size_t)i];
        lane.enabled = fields[0].getIntValue() != 0;
        lane.sourceBar = fields[1].getIntValue();
        lane.steps = fields[2].getIntValue();
        lane.rotation = fields[3].getIntValue();
        lane.mode = fields[4].getIntValue() != 0 ? DrumRhythmMode::fit : DrumRhythmMode::grid;
        lane.cycleBeats = fields[5].getIntValue();
        if (fields.size() == 263) {
            lane.micro = true; lane.delayMs = fields[6].getIntValue();
            for (int s = 0; s < 256; ++s) lane.stepDelayMs[(size_t)s] = fields[s + 7].getIntValue();
        }
    }
    auto checked = candidate;
    for (auto& lane : checked.lanes) {
        if (lane.sourceBar < 0 || lane.sourceBar >= 4) return false;
        lane.enabled = true;
    }
    if (!validateDrumRhythm(checked)) return false;
    out = candidate;
    return true;
}

} // namespace

fable::FableAgent& DrumAudioProcessor::getAgent() {
    if (!agent_) {
        const auto& info = drumParamInfo();
        juce::StringArray presetNames;
        for (const auto& kit : factoryKits()) presetNames.add(juce::String(kit.name));
        agent_ = fable::makeApvtsAgent(*this, apvts, info.data(), info.size(), agentStateGeneration_, [this, presetNames](codeact::Snapshot& snapshot) {
            snapshot.audio = fable::agentAudioMeasurements(agentOutputMeter_.snapshot(), "MAIN bus post-device-FX/output processing; auxiliary buses excluded");
            juce::Array<codeact::Json> effects;
            for (int pad = 0; pad < fable::DR_NPADS; ++pad)
                effects.add(fable::agentFxMeters(fxTelemetry(pad, 0), "pad" + juce::String(pad), "MAIN shared reverb bus"));
            snapshot.meters = fable::agentMeterObservations(snapshot.audio, effects);
            snapshot.references = fable::agentPresetReferences("DR-1", presetNames, getCurrentProgram());
        });
    }
    return *agent_;
}


namespace {
void collectParameterState(const juce::ValueTree& tree,
                           std::unordered_map<std::string, float>& values) {
    const auto id = tree.getProperty("id").toString().toStdString();
    if (!id.empty() && tree.hasProperty("value"))
        values[id] = (float)tree.getProperty("value");
    for (int i = 0; i < tree.getNumChildren(); ++i)
        collectParameterState(tree.getChild(i), values);
}

void sanitizeParameterState(juce::ValueTree& tree,
                            const std::vector<ParamInfo>& info) {
    const auto idStr = tree.getProperty("id").toString().toStdString();
    if (!idStr.empty() && tree.hasProperty("value")) {
        const int pid = drumIdFromString(idStr);
        if (pid >= 0 && pid < (int)info.size()) {
            const auto& d = info[(size_t)pid];
            const float raw = (float)tree.getProperty("value");
            const float clean = std::isfinite(raw)
                ? juce::jlimit(d.min, d.max, raw) : d.def;
            if (!std::isfinite(raw) || raw < d.min || raw > d.max)
                tree.setProperty("value", clean, nullptr);
        }
    }
    for (int i = 0; i < tree.getNumChildren(); ++i) {
        auto child = tree.getChild(i);
        sanitizeParameterState(child, info);
    }
}
}

// ---- construction --------------------------------------------------------

DrumAudioProcessor::DrumAudioProcessor()
    : juce::AudioProcessor(BusesProperties()
          .withOutput("MAIN",  juce::AudioChannelSet::stereo(), true)
          .withOutput("AUX 1", juce::AudioChannelSet::stereo(), false)
          .withOutput("AUX 2", juce::AudioChannelSet::stereo(), false)
          .withOutput("AUX 3", juce::AudioChannelSet::stereo(), false)
          .withOutput("AUX 4", juce::AudioChannelSet::stereo(), false)),
      apvts(*this, nullptr, "PARAMS", createLayout()) {
    // Cache raw atomic pointers, indexed by the engine's flat parameter id.
    const auto& info = drumParamInfo();
    for (int i = 0; i < DR_NUM_PARAMS; ++i)
        rawParams_[(size_t)i] = apvts.getRawParameterValue(info[(size_t)i].pid);

    // The DR-1 table list: 4 drum tables then the 6 WT-1 procedurals, in the
    // exact web order (DRUM_TABLE_NAMES) so kit table indices line up.
    for (auto& g : generateDrumTables())
        tables_.push_back(std::make_shared<const GeneratedTable>(std::move(g)));
    for (auto& g : generateTables())
        tables_.push_back(std::make_shared<const GeneratedTable>(std::move(g)));
    for (auto& g : generateSampledDrumTables())
        tables_.push_back(std::make_shared<const GeneratedTable>(std::move(g)));

    // Boot on TR-VOID sounds and its starter pattern. Later kit recalls only
    // change sounds; pattern selection and editing remain independent.
    const DrumKit& starter = factoryKits().front();
    if ((int)starter.patterns.size() == kPatternBytes)
        std::copy(starter.patterns.begin(), starter.patterns.end(), patterns_.begin());
    const int starterBars = juce::jlimit(1, DR_NPATTERNS, (int)starter.chain.size());
    chain_.assign(starter.chain.begin(), starter.chain.begin() + starterBars);
    setCurrentProgram(0);
    shareSeqState();
}

DrumAudioProcessor::~DrumAudioProcessor() {
    stopTimer();
}

void DrumAudioProcessor::ensureRetireTimer() {
    if (!isTimerRunning() && juce::MessageManager::getInstanceWithoutCreating() != nullptr)
        startTimer(500);
}

void DrumAudioProcessor::timerCallback() {
    engine.drainRetiredTables();
}

// Build the APVTS layout from the canonical descriptor table, using the exact
// same value<->norm mapping as the web app so curves are identical. Grouped
// PAD 01..PAD 16 / SEQ so hosts display each pad's synthesis and FX together.
juce::AudioProcessorValueTreeState::ParameterLayout DrumAudioProcessor::createLayout() {
    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    const auto& info = drumParamInfo();

    auto make = [](const ParamInfo& d) -> std::unique_ptr<juce::RangedAudioParameter> {
        const bool groupFx = d.id >= DG_FX_BASE;
        const int field = groupFx ? DP_FXDRIVE_ON + d.id - DG_FX_BASE : d.id % DPAD_NFIELDS;
        const int version = field >= DP_FXCOMP_SC ? 6 : groupFx ? 5 : field >= DP_FXCOMP_ATT ? 4 : field >= DP_FXEQ_ON ? 3 : field >= DP_FXOTT_ON ? 2 : 1;
        juce::ParameterID pid(d.pid, version);
        // Host-facing name MUST be unique (all 16 pads share short labels);
        // derive it from the id like WT-1 does.
        juce::String name = juce::String(d.pid).replaceCharacter('.', ' ').toUpperCase();
        if (d.kind == Kind::Bool)
            return std::make_unique<juce::AudioParameterBool>(pid, name, d.def != 0.0f);
        if (d.kind == Kind::Enum) {
            juce::StringArray choices;
            for (const auto& s : *d.options) choices.add(s);
            return std::make_unique<juce::AudioParameterChoice>(pid, name, choices, (int)d.def);
        }
        ParamInfo di = d; // captured copy: custom range matching normToValue/valueToNorm
        juce::NormalisableRange<float> range(
            d.min, d.max,
            [di](float, float, float n) { return normToValue(di, n); },
            [di](float, float, float v) { return valueToNorm(di, v); });
        if (d.curve == Curve::Int) range.interval = 1.0f;
        return std::make_unique<juce::AudioParameterFloat>(pid, name, range, d.def);
    };

    for (int pad = 0; pad < DR_NPADS; ++pad) {
        auto g = std::make_unique<juce::AudioProcessorParameterGroup>(
            "pad" + juce::String(pad), juce::String::formatted("PAD %02d", pad + 1), " | ");
        for (int f = 0; f < DP_FXEQ_ON; ++f)
            g->addChild(make(info[(size_t)dpid(pad, f)]));
        layout.add(std::move(g));
    }
    auto seq = std::make_unique<juce::AudioProcessorParameterGroup>("seq", "SEQ", " | ");
    for (int i : {(int)DG_SEQ_BPM, (int)DG_MASTER_SWING, (int)DG_MASTER_VOLUME})
        seq->addChild(make(info[(size_t)i]));
    layout.add(std::move(seq));
    // Keep every pre-EQ host parameter at its established index.
    for (int pad = 0; pad < DR_NPADS; ++pad) {
        auto eq = std::make_unique<juce::AudioProcessorParameterGroup>(
            "padEq" + juce::String(pad), "PAD " + juce::String(pad + 1) + " EQ", " | ");
        for (int f = DP_FXEQ_ON; f < DP_FXCOMP_ATT; ++f)
            eq->addChild(make(info[(size_t)dpid(pad, f)]));
        layout.add(std::move(eq));
    }
    // Append new controls after every established pad EQ automation position.
    for (int pad = 0; pad < DR_NPADS; ++pad) {
        auto color = std::make_unique<juce::AudioProcessorParameterGroup>(
            "padColor" + juce::String(pad), "PAD " + juce::String(pad + 1) + " DYNAMICS / DRIVE", " | ");
        for (int f = DP_FXCOMP_ATT; f < DP_FXCOMP_SC; ++f)
            color->addChild(make(info[(size_t)dpid(pad, f)]));
        layout.add(std::move(color));
    }
    auto groupFx = std::make_unique<juce::AudioProcessorParameterGroup>("groupFx", "DRUM GROUP CHANNEL STRIP", " | ");
    for (int field = DP_FXDRIVE_ON; field < DP_FXCOMP_SC; ++field)
        groupFx->addChild(make(info[(size_t)dgfx(field)]));
    layout.add(std::move(groupFx));
    // COMP side-chain fields come last so every earlier host position holds.
    auto keys = std::make_unique<juce::AudioProcessorParameterGroup>("sidechain", "COMP SIDE-CHAIN", " | ");
    for (int pad = 0; pad < DR_NPADS; ++pad)
        for (int f = DP_FXCOMP_SC; f < DPAD_NFIELDS; ++f)
            keys->addChild(make(info[(size_t)dpid(pad, f)]));
    for (int field = DP_FXCOMP_SC; field < DPAD_NFIELDS; ++field)
        keys->addChild(make(info[(size_t)dgfx(field)]));
    layout.add(std::move(keys));
    return layout;
}

void DrumAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock) {
    agentOutputMeter_.prepare(sampleRate, getMainBusNumOutputChannels());
    engine.prepare(sampleRate);
    engine.enablePadFx(true);
    // Snap current APVTS parameter values into the engine so block 0 does not
    // ramp from defaultDrumParams() to the active kit.
    DrumParamArray initP = defaultDrumParams();
    for (int i = 0; i < DR_NUM_PARAMS; ++i)
        if (rawParams_[(size_t)i])
            initP[(size_t)i] = rawParams_[(size_t)i]->load(std::memory_order_relaxed);
    engine.setParams(initP);
    rebuildEngineTables();
    const int latency = engine.latencySamples();
    setLatencySamples(latency);
    // Backing storage for disabled AUX buses so the engine's 5x2 output API
    // always gets valid pointers; sized generously here so processBlock never
    // allocates — oversized host blocks are rendered in chunks instead.
    const int cap = std::max(samplesPerBlock, 8192);
    scratch_.setSize(2 * DR_NBUSES, cap);
    bypassDry_.setSize(2, cap);
    bypassDelayL_.prepare(std::max(1, latency + 4));
    bypassDelayR_.prepare(std::max(1, latency + 4));
    bypassStep_ = 1.0f / (float)std::max(1, (int)std::lround(0.008 * std::max(1.0, sampleRate)));
    bypassMix_ = 0.0f;
    hasRenderedActive_ = false;
    currentSr_.store(sampleRate, std::memory_order_relaxed);
    // Re-sync sequencer content into the (possibly reset) engine.
    shareSeqState();
    ensureRetireTimer();
}

void DrumAudioProcessor::reset() {
    engine.reset();
    bypassDelayL_.reset();
    bypassDelayR_.reset();
    bypassMix_ = 0.0f;
    hasRenderedActive_ = false;
    agentOutputMeter_.reset();
}

bool DrumAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const {
    if (layouts.getChannelSet(false, 0) != juce::AudioChannelSet::stereo())
        return false; // MAIN must be stereo
    for (int b = 1; b < DR_NBUSES; ++b) {
        auto s = layouts.getChannelSet(false, b);
        if (!s.isDisabled() && s != juce::AudioChannelSet::stereo())
            return false; // each AUX: stereo or disabled
    }
    return true;
}

// ---- tables ---------------------------------------------------------------

const fable::GeneratedTable* DrumAudioProcessor::tableAt(int idx) const {
    if (idx < 0) return nullptr;
    if (idx < (int)tables_.size()) return tables_[(size_t)idx].get();
    int u = idx - (int)tables_.size();
    if (u < (int)userTables_.size()) return userTables_[(size_t)u].table.get();
    return nullptr; // empty user slot
}

juce::String DrumAudioProcessor::tableName(int idx) const {
    if (idx >= 0 && idx < (int)tables_.size())
        return juce::String(DRUM_TABLE_NAMES[(size_t)idx]);
    int u = idx - (int)tables_.size();
    if (u >= 0 && u < (int)userTables_.size())
        return juce::String(userTables_[(size_t)u].name);
    if (idx >= 0 && idx < (int)drumTableSlotNames().size())
        return juce::String(drumTableSlotNames()[(size_t)idx]); // empty "USER n"
    return "-";
}

void DrumAudioProcessor::rebuildEngineTables() {
    ++tablesGen_;
    std::vector<TablePtr> all;
    all.reserve(tables_.size() + userTables_.size());
    for (const auto& t : tables_) all.push_back(t);
    for (const auto& u : userTables_) all.push_back(u.table);
    engine.setTables(std::move(all)); // thread-safe swap; shares data, copies nothing
    ensureRetireTimer();
}

int DrumAudioProcessor::addUserTableForPad(int pad, fable::UserTable t) {
    if (pad < 0 || pad >= DR_NPADS) return -1;
    if ((int)userTables_.size() >= MAX_USER_TABLES) return -1;
    userTables_.push_back(std::move(t));
    rebuildEngineTables();
    const int idx = (int)tables_.size() + (int)userTables_.size() - 1;
    if (auto* p = apvts.getParameter("pad" + juce::String(pad) + ".oscA.table"))
        p->setValueNotifyingHost(p->convertTo0to1((float)idx));
    return idx;
}

// ---- pads / transport / selection (message thread) ------------------------

void DrumAudioProcessor::pushCmd(int type, int a, float v) {
    int s1, sz1, s2, sz2;
    cmdFifo_.prepareToWrite(1, s1, sz1, s2, sz2);
    if (sz1 > 0)      cmds_[(size_t)s1] = { type, a, v };
    else if (sz2 > 0) cmds_[(size_t)s2] = { type, a, v };
    cmdFifo_.finishedWrite(sz1 + sz2);
}

void DrumAudioProcessor::triggerPad(int pad, float vel) {
    if (pad < 0 || pad >= DR_NPADS) return;
    pushCmd(CmdTrigger, pad, juce::jlimit(0.0f, 1.0f, vel));
}

void DrumAudioProcessor::setSeqPlaying(bool on) {
    pushCmd(on ? CmdPlay : CmdStop, 0, 0);
    seqPlaying_.store(on); // optimistic; processBlock republishes the engine's state
}

void DrumAudioProcessor::setSelectedPad(int i) {
    selectedPad_ = juce::jlimit(0, DR_NPADS - 1, i);
    patchContextRevision_.fetch_add(1, std::memory_order_relaxed);
    pushCmd(CmdSelect, selectedPad_, 0);
    selectionBroadcaster.sendChangeMessage();
}

// ---- patterns / chain / names (message thread) -----------------------------

// Publish a complete sequencer edit; a newer edit may replace an unread one.
void DrumAudioProcessor::shareSeqState() {
    auto& snapshot = seqSnapshots_[seqWrite_];
    snapshot.patterns = patterns_;
    snapshot.chainSize = (int)chain_.size(); // all native writers cap at DR_NPATTERNS
    std::copy(chain_.begin(), chain_.end(), snapshot.chain.begin());
    snapshot.hasRhythm = hasRhythm_;
    snapshot.rhythm = rhythm_;
    // Lanes compile against the current length and POLY rhythm (FIT lanes).
    fable::compileAutomation(snapshot.automation, automation_, (int)chain_.size(),
                             hasRhythm_ ? &rhythm_ : nullptr, fable::Machine::DR1);
    seqWrite_ = seqMiddle_.exchange(seqWrite_ | kSeqDirty, std::memory_order_acq_rel) & ~kSeqDirty;
}

void DrumAudioProcessor::setSequenceAutomation(const std::vector<fable::AutoLane>& lanes, bool history) {
    if (!fable::validateAutomation(lanes, fable::Machine::DR1)) return;
    if (history) pushAutomationUndo();
    automation_ = lanes;
    programDirty_.markEdited();
    shareSeqState();
}
void DrumAudioProcessor::undoAutomation() {
    std::vector<fable::AutoLane> restored;
    if (automationHistory_.undo(automation_, restored)) setSequenceAutomation(restored, false);
}
void DrumAudioProcessor::redoAutomation() {
    std::vector<fable::AutoLane> restored;
    if (automationHistory_.redo(automation_, restored)) setSequenceAutomation(restored, false);
}

uint8_t DrumAudioProcessor::getStep(int pattern, int pad, int step) const {
    if (pattern < 0 || pattern >= DR_NPATTERNS || pad < 0 || pad >= DR_NPADS
        || step < 0 || step >= DR_STEPS) return 0;
    return patterns_[(size_t)(pattern * DR_NPADS * DR_STEPS + pad * DR_STEPS + step)];
}

void DrumAudioProcessor::setStep(int pattern, int pad, int step, uint8_t v) {
    if (pattern < 0 || pattern >= DR_NPATTERNS || pad < 0 || pad >= DR_NPADS
        || step < 0 || step >= DR_STEPS) return;
    patterns_[(size_t)(pattern * DR_NPADS * DR_STEPS + pad * DR_STEPS + step)] =
        (uint8_t)juce::jmin((int)v, 2);
    programDirty_.markEdited();
    shareSeqState();
}

// Finding D6: this used to throw the caller's chain away and store
// iota(0..bars-1), so a non-linear chain (a kit's, a saved session's, or the
// web app's) silently became "play pattern N in bar N". The engine supports an
// arbitrary chain (DrumEngine::setChain) — store what the caller asked for.
void DrumAudioProcessor::setChain(std::vector<int> c) {
    const int bars = juce::jlimit(1, DR_NPATTERNS, (int)c.size());
    if (c.empty()) chain_.assign(1, 0);
    else chain_.assign(c.begin(), c.begin() + bars);
    for (int& v : chain_) v = juce::jlimit(0, DR_NPATTERNS - 1, v);
    programDirty_.markEdited();
    shareSeqState();
}

fui::DrumSequence DrumAudioProcessor::getSequence() const {
    return { std::vector<uint8_t>(patterns_.begin(), patterns_.end()), chain_, hasRhythm_, rhythm_, configuredLanes_ };
}

bool DrumAudioProcessor::commitSequence(const fui::DrumSequence& s) {
    if (s.steps.size() != patterns_.size() || s.chain.empty() || s.chain.size() > 4) return false;
    for (auto v : s.steps) if (v > 2) return false;
    for (auto v : s.chain) if (v < 0 || v >= 4) return false;
    if (s.hasRhythm) {
        // Validate retained (disabled) configurations as well as sounding lanes.
        auto checked = s.rhythm;
        for (auto& lane : checked.lanes) {
            if (lane.sourceBar < 0 || lane.sourceBar >= 4) return false;
            lane.enabled = true;
        }
        if (!validateDrumRhythm(checked)) return false;
    }
    std::copy(s.steps.begin(), s.steps.end(), patterns_.begin());
    chain_ = s.chain; hasRhythm_ = s.hasRhythm; rhythm_ = s.rhythm; configuredLanes_ = s.configuredLanes;
    programDirty_.markEdited();
    shareSeqState();
    return true;
}

bool DrumAudioProcessor::loadFactoryPatternPreset(int index) {
    const auto& presets = factoryPatternPresets();
    if (index < 0 || index >= (int)presets.size()) return false;
    const auto& preset = presets[(size_t)index];
    if (preset.patterns.size() != patterns_.size() || preset.chain.empty()) return false;
    auto next = getSequence();
    next.steps = preset.patterns;
    next.chain = preset.chain;
    next.hasRhythm = false;
    next.rhythm = DrumRhythm{};
    next.configuredLanes = 0;
    if (!commitSequence(next)) return false;
    setEditPattern(0);
    return true;
}

void DrumAudioProcessor::setDrumRhythm(const fable::DrumRhythm& rhythm) {
    auto s = getSequence(); s.hasRhythm = true; s.rhythm = rhythm; s.configuredLanes = 0xffff;
    commitSequence(s);
}

void DrumAudioProcessor::clearDrumRhythm() {
    auto s = getSequence(); s.hasRhythm = false; s.rhythm = {}; s.configuredLanes = 0;
    commitSequence(s);
}

void DrumAudioProcessor::setEditPattern(int p) {
    editPattern_ = juce::jlimit(0, DR_NPATTERNS - 1, p);
}

juce::String DrumAudioProcessor::getPadName(int i) const {
    return (i >= 0 && i < DR_NPADS) ? padNames_[(size_t)i] : juce::String();
}

void DrumAudioProcessor::setPadName(int i, juce::String n) {
    if (i < 0 || i >= DR_NPADS) return;
    n = n.replaceCharacter('\n', ' ').trim();
    padNames_[(size_t)i] = n.substring(0, 14);
    programDirty_.markEdited();
}

// ---- kits as programs ------------------------------------------------------

void DrumAudioProcessor::setCurrentProgram(int index) {
    agentStateGeneration_.fetch_add(1);
    const auto& kits = factoryKits();
    if (index < 0 || index >= (int)kits.size()) return;
    patchContextRevision_.fetch_add(1, std::memory_order_relaxed);
    currentProgram_ = index;
    fui::ProgramDirtyTracker::LoadScope loading(programDirty_);
    const DrumKit& kit = kits[(size_t)index];

    // Apply kit values onto the APVTS so the host + UI reflect them (WT-1 scheme).
    DrumParamArray pv = applyKit(kit);
    // Tempo belongs to the pattern/transport, not the sound kit.
    if (rawParams_[(size_t)DG_SEQ_BPM] != nullptr)
        pv[(size_t)DG_SEQ_BPM] = rawParams_[(size_t)DG_SEQ_BPM]->load();
    const auto& info = drumParamInfo();
    for (int i = 0; i < DR_NUM_PARAMS; ++i) {
        if (auto* param = apvts.getParameter(info[(size_t)i].pid)) {
            const auto& d = info[(size_t)i];
            float norm = (d.kind == Kind::Bool) ? (pv[(size_t)i] != 0.0f ? 1.0f : 0.0f)
                       : (d.kind == Kind::Enum) ? param->convertTo0to1(pv[(size_t)i])
                       : valueToNorm(d, pv[(size_t)i]);
            param->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, norm));
        }
    }

    // The sequencer has its own pattern library and state. Kit recall changes
    // only the sound and pad labels, preserving patterns, chain and POLY data.
    for (int i = 0; i < DR_NPADS; ++i)
        padNames_[(size_t)i] = juce::String(kit.padNames[(size_t)i]);
    selectionBroadcaster.sendChangeMessage(); // pad names / bindings changed
}

// ---- pad patches -------------------------------------------------------------

void DrumAudioProcessor::applyFactoryPatch(int index) {
    const auto& bank = factoryPatches();
    if (index < 0 || index >= (int)bank.size()) return;
    const auto& info = drumParamInfo();
    for (const auto& [id, v] : applyPatchToPad(selectedPad_, bank[(size_t)index])) {
        if (auto* param = apvts.getParameter(info[(size_t)id].pid)) {
            const auto& d = info[(size_t)id];
            float norm = (d.kind == Kind::Bool) ? (v != 0.0f ? 1.0f : 0.0f)
                       : (d.kind == Kind::Enum) ? param->convertTo0to1(v)
                       : valueToNorm(d, v);
            param->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, norm));
        }
    }
}

std::vector<float> DrumAudioProcessor::captureParamValues() {
    return fui::readAllParams(apvts, drumParamInfo());
}

void DrumAudioProcessor::restoreKit(int program, const std::vector<float>& values,
                                    const std::array<juce::String, DR_NPADS>& names, bool dirty) {
    agentStateGeneration_.fetch_add(1);
    patchContextRevision_.fetch_add(1, std::memory_order_relaxed);
    if (program >= 0 && program < (int)factoryKits().size()) currentProgram_ = program;
    {
        fui::ProgramDirtyTracker::LoadScope loading(programDirty_);
        fui::writeAllParams(apvts, drumParamInfo(), values);
    }
    padNames_ = names;
    selectionBroadcaster.sendChangeMessage();
    programDirty_.setDirty(dirty);
}

void DrumAudioProcessor::restorePadFields(const std::vector<std::pair<int, float>>& fields, bool dirty) {
    const auto& info = drumParamInfo();
    for (const auto& [id, v] : fields)
        if (id >= 0 && id < (int)info.size()) fui::writeParamPlain(apvts, info[(size_t)id], v);
    programDirty_.setDirty(dirty);
}

const juce::String DrumAudioProcessor::getProgramName(int index) {
    const auto& kits = factoryKits();
    if (index < 0 || index >= (int)kits.size()) return {};
    return juce::String(kits[(size_t)index].name);
}

// ---- audio ------------------------------------------------------------------

void DrumAudioProcessor::renderEngineSegments(juce::AudioBuffer<float>& buffer, juce::MidiBuffer* midi) {
    const int n = buffer.getNumSamples();
    float* base[DR_NBUSES][2];
    bool busReal[DR_NBUSES];
    for (int b = 0; b < DR_NBUSES; ++b) {
        auto bb = getBusBuffer(buffer, false, b);
        busReal[b] = bb.getNumChannels() >= 2;
        if (busReal[b]) {
            base[b][0] = bb.getWritePointer(0);
            base[b][1] = bb.getWritePointer(1);
        } else {
            base[b][0] = scratch_.getWritePointer(2 * b);
            base[b][1] = scratch_.getWritePointer(2 * b + 1);
        }
    }
    auto mainBus = getBusBuffer(buffer, false, 0);
    float* monoMain = mainBus.getNumChannels() == 1 ? mainBus.getWritePointer(0) : nullptr;
    const int cap = scratch_.getNumSamples();
    int pos = 0;
    auto renderTo = [&](int end) {
        while (pos < end) {
            const int len = std::min(end - pos, cap);
            float* outs[DR_NBUSES][2];
            for (int b = 0; b < DR_NBUSES; ++b) {
                const int off = busReal[b] ? pos : 0; // scratch reused per chunk
                outs[b][0] = base[b][0] + off;
                outs[b][1] = base[b][1] + off;
            }
            engine.render(outs, len);                // zero-fills all 10, then pads accumulate
            if (monoMain)
                for (int i = 0; i < len; ++i)
                    monoMain[pos + i] = 0.5f * (outs[0][0][i] + outs[0][1][i]);
            pos += len;
        }
    };
    if (midi) {
        // MIDI: notes 36-51 trigger pads 0-15 through the same path as the
        // sequencer (choke groups, v2l/v2m, hit flags). CC 123 (All Notes Off)
        // fades sounding pads smoothly; CC 120 (All Sound Off) kills immediately.
        for (const auto meta : *midi) {
            renderTo(juce::jlimit(0, n, meta.samplePosition));
            const auto m = meta.getMessage();
            if (m.isNoteOn()) {
                const int note = m.getNoteNumber();
                if (note >= DR_MIDI_BASE && note < DR_MIDI_BASE + DR_NPADS)
                    engine.trigger(note - DR_MIDI_BASE, m.getFloatVelocity());
                midiGlow_.store(20, std::memory_order_relaxed);
            } else if (m.isAllNotesOff()) {
                engine.releaseAll();
            } else if (m.isAllSoundOff()) {
                engine.panic();
            }
        }
    }
    renderTo(n);
}

void DrumAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) {
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    if (n <= 0) return;
    auto mainBus = getBusBuffer(buffer, false, 0);
    const int cap = scratch_.getNumSamples();
    if (mainBus.getNumChannels() == 0 || cap <= 0) {
        buffer.clear();
        return;
    }
    for (int b = 0; b < DR_NBUSES; ++b) {
        auto bb = getBusBuffer(buffer, false, b);
        for (int ch = 2; ch < bb.getNumChannels(); ++ch)
            bb.clear(ch, 0, n);
    }

    // Keep the bypass dry delay primed with incoming MAIN audio; if returning
    // from bypass (bypassMix_ > 0), capture the delayed dry signal for the
    // click-free crossfade below.
    const int lat = getLatencySamples();
    const bool fadingFromBypass = bypassMix_ > 0.0f && bypassDry_.getNumSamples() > 0;
    const int fadeCount = fadingFromBypass ? std::min(n, bypassDry_.getNumSamples()) : 0;
    {
        const float* inL = mainBus.getReadPointer(0);
        const float* inR = mainBus.getNumChannels() > 1 ? mainBus.getReadPointer(1) : inL;
        float* dryL = fadingFromBypass ? bypassDry_.getWritePointer(0) : nullptr;
        float* dryR = fadingFromBypass ? bypassDry_.getWritePointer(1) : nullptr;
        for (int i = 0; i < n; ++i) {
            bypassDelayL_.write(inL[i]);
            bypassDelayR_.write(inR[i]);
            if (i < fadeCount) {
                dryL[i] = lat > 0 ? bypassDelayL_.read((double)(lat + 1)) : inL[i];
                dryR[i] = lat > 0 ? bypassDelayR_.read((double)(lat + 1)) : inR[i];
            }
        }
    }
    hasRenderedActive_ = true;

    // Pull current parameter values into the engine's flat array.
    auto& p = engine.params();
    for (int i = 0; i < DR_NUM_PARAMS; ++i)
        if (rawParams_[(size_t)i]) {
            const float value = rawParams_[(size_t)i]->load(std::memory_order_relaxed);
            if (!engine.holdAutomatedParam(i, value)) p[(size_t)i] = value;  // automated ids keep their lane
        }

    // Host sync. A reported tempo overrides seq.bpm; a rolling transport that
    // also reports song position slaves the whole sequencer to the host
    // (steps derive from ppq — the standard JUCE AudioPlayHead behavior).
    // Without ppq (or stopped) the internal play button drives the clock.
    bool synced = false; double bpm = 0;
    bool hostRolling = false; double ppq = 0; bool hasPpq = false;
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition()) {
            if (auto b = pos->getBpm()) { bpm = *b; synced = bpm > 0; }
            hostRolling = pos->getIsPlaying();
            if (auto q = pos->getPpqPosition()) { ppq = *q; hasPpq = true; }
        }
    engine.setBpmOverride(synced ? bpm : 0.0);
    engine.setHostTransport(ppq, synced ? bpm : 120.0,
                            hostRolling && hasPpq && synced);
    hostSynced_.store(synced, std::memory_order_relaxed);
    hostPlaying_.store(hostRolling, std::memory_order_relaxed);
    hostBpm_.store(synced ? bpm : 0.0, std::memory_order_relaxed);

    // Drain the UI command FIFO (audition/transport/selection).
    {
        int s1, sz1, s2, sz2;
        cmdFifo_.prepareToRead(cmdFifo_.getNumReady(), s1, sz1, s2, sz2);
        auto run = [&](int start, int count) {
            for (int i = 0; i < count; ++i) {
                const Cmd& c = cmds_[(size_t)(start + i)];
                switch (c.type) {
                    case CmdTrigger: engine.trigger(c.a, c.v); break;
                    case CmdPlay:    engine.play();            break;
                    case CmdStop:    engine.stop();            break;
                    case CmdSelect:  engine.selectPad(c.a);    break;
                }
            }
        };
        run(s1, sz1); run(s2, sz2);
        cmdFifo_.finishedRead(sz1 + sz2);
    }

    // Acquire the newest complete pattern/chain edit. The previous read slot
    // becomes available to the producer only after this exchange.
    if (seqMiddle_.load(std::memory_order_acquire) & kSeqDirty) {
        seqRead_ = seqMiddle_.exchange(seqRead_, std::memory_order_acq_rel) & ~kSeqDirty;
        const auto& snapshot = seqSnapshots_[seqRead_];
        engine.setPatterns(snapshot.patterns.data(), (int)snapshot.patterns.size());
        engine.setChain(snapshot.chain.data(), snapshot.chainSize);
        engine.setDrumRhythm(snapshot.hasRhythm ? &snapshot.rhythm : nullptr);
        engine.setSequenceAutomation(&snapshot.automation);
    }

    renderEngineSegments(buffer, &midi);

    // Click-free ramp back from bypass (bypassMix_ 1 -> 0 over ~8 ms).
    if (bypassMix_ > 0.0f) {
        const float* dryL = bypassDry_.getReadPointer(0);
        const float* dryR = bypassDry_.getReadPointer(1);
        float* outL = mainBus.getWritePointer(0);
        float* outR = mainBus.getNumChannels() > 1 ? mainBus.getWritePointer(1) : nullptr;
        float m = bypassMix_;
        for (int i = 0; i < n; ++i) {
            m = std::max(0.0f, m - bypassStep_);
            const float wet = 1.0f - m;
            const float dL = i < fadeCount ? dryL[i] : 0.0f;
            const float dR = i < fadeCount ? dryR[i] : 0.0f;
            if (outR) {
                outL[i] = outL[i] * wet + dL * m;
                outR[i] = outR[i] * wet + dR * m;
            } else {
                outL[i] = outL[i] * wet + 0.5f * (dL + dR) * m;
            }
            for (int b = 1; b < DR_NBUSES; ++b) {
                auto bb = getBusBuffer(buffer, false, b);
                if (bb.getNumChannels() >= 2) {
                    bb.getWritePointer(0)[i] *= wet;
                    bb.getWritePointer(1)[i] *= wet;
                }
            }
        }
        bypassMix_ = m;
    }

    // Publish transport/viz feedback for the editor.
    for (int i = 0; i < 16; ++i) lanePositions_[(size_t)i].store(engine.lanePosition(i) + 1, std::memory_order_relaxed);
    curStep_.store(engine.currentStep(), std::memory_order_relaxed);
    curPattern_.store(engine.currentPattern(), std::memory_order_relaxed);
    seqPlaying_.store(engine.isPlaying(), std::memory_order_relaxed);
    automationSteps_.store(engine.sequenceAutomationSteps(), std::memory_order_relaxed);
    hitFlags_.fetch_or(engine.consumeHits(), std::memory_order_relaxed);
    vizA_.store(engine.vizA, std::memory_order_relaxed);
    vizB_.store(engine.vizB, std::memory_order_relaxed);
    for (int pad = 0; pad < fable::DR_NPADS; ++pad) {
        liveDrumFilter_[(size_t)pad][0].store(engine.vizCut[(size_t)pad], std::memory_order_relaxed);
        liveDrumFilter_[(size_t)pad][1].store(engine.vizRes[(size_t)pad], std::memory_order_relaxed);
    }
    vizEnv_.store(engine.vizEnv, std::memory_order_relaxed);
    if (int g = midiGlow_.load(std::memory_order_relaxed); g > 0)
        midiGlow_.store(g - 1, std::memory_order_relaxed);

    // Post-FX scope ring buffer (MAIN mono mix, atomic publish).
    {
        const float* l0 = mainBus.getReadPointer(0);
        const float* r0 = mainBus.getNumChannels() > 1 ? mainBus.getReadPointer(1) : l0;
        int w = scopeW_.load(std::memory_order_relaxed);
        for (int i = 0; i < n; ++i)
            scopeBuf_[(size_t)((w + i) & (kScopeSize - 1))].store(0.5f * (l0[i] + r0[i]), std::memory_order_relaxed);
        scopeW_.store(w + n, std::memory_order_release);
        outputTap_->write(l0, r0, n);
    }
    // Fixed-window measurement of the actual final MAIN bus only (AUX excluded). No allocation or locking.
    const float* meterChannels[2] { mainBus.getNumChannels() > 0 ? mainBus.getReadPointer(0) : nullptr,
        mainBus.getNumChannels() > 1 ? mainBus.getReadPointer(1) : nullptr };
    agentOutputMeter_.process(meterChannels, mainBus.getNumChannels(), mainBus.getNumSamples());
}

void DrumAudioProcessor::processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) {
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    if (n <= 0) return;
    auto mainBus = getBusBuffer(buffer, false, 0);
    const int cap = scratch_.getNumSamples();
    if (mainBus.getNumChannels() == 0 || cap <= 0) {
        buffer.clear();
        return;
    }
    for (int b = 0; b < DR_NBUSES; ++b) {
        auto bb = getBusBuffer(buffer, false, b);
        for (int ch = 2; ch < bb.getNumChannels(); ++ch)
            bb.clear(ch, 0, n);
    }

    const int lat = getLatencySamples();
    // If bypassed from initial state (never rendered active), snap straight to
    // unity dry delay so bypass latency tests see exact latency on sample 0.
    if (!hasRenderedActive_) bypassMix_ = 1.0f;

    float* outL = mainBus.getWritePointer(0);
    float* outR = mainBus.getNumChannels() > 1 ? mainBus.getWritePointer(1) : nullptr;

    if (bypassMix_ >= 1.0f || bypassDry_.getNumSamples() <= 0) {
        // Pure latency-preserving dry bypass on MAIN; clear AUX buses.
        for (int i = 0; i < n; ++i) {
            const float inL = outL[i];
            const float inR = outR ? outR[i] : inL;
            bypassDelayL_.write(inL);
            bypassDelayR_.write(inR);
            const float dL = lat > 0 ? bypassDelayL_.read((double)(lat + 1)) : inL;
            const float dR = lat > 0 ? bypassDelayR_.read((double)(lat + 1)) : inR;
            if (outR) { outL[i] = dL; outR[i] = dR; }
            else      { outL[i] = 0.5f * (dL + dR); }
        }
        for (int b = 1; b < DR_NBUSES; ++b) {
            auto bb = getBusBuffer(buffer, false, b);
            bb.clear();
        }
        return;
    }

    // Transitioning active -> bypassed: capture delayed dry, render active tail
    // without new MIDI triggers, and crossfade smoothly over ~8 ms.
    const int fadeCount = std::min(n, bypassDry_.getNumSamples());
    float* dryL = bypassDry_.getWritePointer(0);
    float* dryR = bypassDry_.getWritePointer(1);
    for (int i = 0; i < n; ++i) {
        const float inL = outL[i];
        const float inR = outR ? outR[i] : inL;
        bypassDelayL_.write(inL);
        bypassDelayR_.write(inR);
        if (i < fadeCount) {
            dryL[i] = lat > 0 ? bypassDelayL_.read((double)(lat + 1)) : inL;
            dryR[i] = lat > 0 ? bypassDelayR_.read((double)(lat + 1)) : inR;
        }
    }
    renderEngineSegments(buffer, nullptr);
    float m = bypassMix_;
    for (int i = 0; i < n; ++i) {
        m = std::min(1.0f, m + bypassStep_);
        const float wet = 1.0f - m;
        const float dL = i < fadeCount ? dryL[i] : 0.0f;
        const float dR = i < fadeCount ? dryR[i] : 0.0f;
        if (outR) {
            outL[i] = outL[i] * wet + dL * m;
            outR[i] = outR[i] * wet + dR * m;
        } else {
            outL[i] = outL[i] * wet + 0.5f * (dL + dR) * m;
        }
        for (int b = 1; b < DR_NBUSES; ++b) {
            auto bb = getBusBuffer(buffer, false, b);
            if (bb.getNumChannels() >= 2) {
                bb.getWritePointer(0)[i] *= wet;
                bb.getWritePointer(1)[i] *= wet;
            }
        }
    }
    bypassMix_ = m;
}

void DrumAudioProcessor::readScope(float* dst, int n) const {
    if (!dst || n <= 0) return;
    int w = scopeW_.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        dst[i] = scopeBuf_[(size_t)((w - n + i) & (kScopeSize - 1))].load(std::memory_order_relaxed);
}

// ---- state ------------------------------------------------------------------

void DrumAudioProcessor::getStateInformation(juce::MemoryBlock& destData) {
    auto state = apvts.copyState();
    if (!state.isValid()) return;
    // WT-1 scheme extended: parameter tree + user-table pool + a DRUM child
    // carrying the non-param session (patterns/chain/names/selection).
    juce::ValueTree root("DR1STATE");
    root.setProperty("schemaVersion", 1, nullptr);
    root.appendChild(state, nullptr);

    juce::ValueTree pool("USERTABLES");
    for (const auto& u : userTables_) {
        juce::ValueTree t("TABLE");
        t.setProperty("name", juce::String(u.name), nullptr);
        t.setProperty("frames", u.frames, nullptr);
        t.setProperty("wave", juce::Base64::toBase64(u.wave.data(),
                       u.wave.size() * sizeof(float)), nullptr);
        pool.appendChild(t, nullptr);
    }
    root.appendChild(pool, nullptr);

    juce::ValueTree drum("DRUM");
    drum.setProperty("patterns",
        juce::Base64::toBase64(patterns_.data(), patterns_.size()), nullptr);
    juce::StringArray chainStr;
    for (int c : chain_) chainStr.add(juce::String(c));
    drum.setProperty("chain", chainStr.joinIntoString(","), nullptr);
    juce::StringArray names;
    for (const auto& nm : padNames_) names.add(nm);
    drum.setProperty("padNames", names.joinIntoString("\n"), nullptr);
    drum.setProperty("selectedPad", selectedPad_, nullptr);
    drum.setProperty("editPattern", editPattern_, nullptr);
    if (hasRhythm_) {
        drum.setProperty("configuredLanes", (int)configuredLanes_, nullptr);
        drum.setProperty("rhythmVersion", (int)rhythm_.v, nullptr);
        drum.setProperty("rhythm", encodeDrumRhythm(rhythm_), nullptr);
    }
    if (!automation_.empty())
        drum.setProperty("automation", juce::JSON::toString(fable::automationToVar(automation_), false, 17), nullptr);
    root.appendChild(drum, nullptr);

    if (auto xml = root.createXml()) copyXmlToBinary(*xml, destData);
}

void DrumAudioProcessor::setStateInformation(const void* data, int sizeInBytes) {
    ++sequenceContextRevision_;
    agentStateGeneration_.fetch_add(1);
    auto xml = getXmlFromBinary(data, sizeInBytes);
    if (!xml) return;

    patchContextRevision_.fetch_add(1, std::memory_order_relaxed);
    fui::ProgramDirtyTracker::LoadScope loading(programDirty_);

    juce::ValueTree params, pool, drum;
    if (xml->hasTagName("DR1STATE")) {
        auto root = juce::ValueTree::fromXml(*xml);
        params = root.getChildWithName(apvts.state.getType());
        pool   = root.getChildWithName("USERTABLES");
        drum   = root.getChildWithName("DRUM");
    } else if (xml->hasTagName(apvts.state.getType())) {
        params = juce::ValueTree::fromXml(*xml); // legacy: bare parameter tree
    }

    // 1. User tables first so oscA.table indices resolve when params apply.
    userTables_.clear();
    if (pool.isValid()) {
        for (int i = 0; i < pool.getNumChildren()
                        && (int)userTables_.size() < MAX_USER_TABLES; ++i) {
            auto t = pool.getChild(i);
            juce::String name = t.getProperty("name", "USER");
            int frames = (int)t.getProperty("frames", 1);
            juce::MemoryOutputStream raw;
            if (juce::Base64::convertFromBase64(raw, t.getProperty("wave", "").toString())) {
                // Cap the decoded float count so corrupt/hostile state can't
                // trigger a huge allocation (userTableFromWave clamps frames too).
                size_t maxFloats = (size_t)MAX_FRAMES * SIZE;
                int nf = (int)std::min((size_t)(raw.getDataSize() / sizeof(float)), maxFloats);
                if (nf > 0) {
                    std::vector<float> wave((size_t)nf);
                    std::memcpy(wave.data(), raw.getData(), (size_t)nf * sizeof(float));
                    userTables_.push_back(userTableFromWave(name.toStdString(), frames, wave));
                }
            }
        }
    }
    rebuildEngineTables();

    // 2. Patterns / chain / names / selection.
    hasRhythm_ = false;
    rhythm_ = DrumRhythm{};
    configuredLanes_ = 0;
    if (drum.isValid()) {
        // Legacy states have no rhythm property and must explicitly disable
        // any POLY state left on a reused processor instance.
        if (drum.hasProperty("rhythm")) {
            DrumRhythm restored;
            if (decodeDrumRhythm(drum.getProperty("rhythm", "").toString(),
                                 (int)drum.getProperty("rhythmVersion", 0), restored)) {
                rhythm_ = restored;
                configuredLanes_ = (uint16_t)(int)drum.getProperty("configuredLanes", 65535);
                hasRhythm_ = true;
            }
        }
        juce::MemoryOutputStream raw;
        if (juce::Base64::convertFromBase64(raw, drum.getProperty("patterns", "").toString())
            && raw.getDataSize() == patterns_.size()) {
            std::memcpy(patterns_.data(), raw.getData(), patterns_.size());
            for (auto& b : patterns_) if (b > 2) b = 2;
        }
        juce::StringArray chainStr;
        chainStr.addTokens(drum.getProperty("chain", "").toString(), ",", "");
        std::vector<int> c;
        for (const auto& s : chainStr)
            if (s.trim().isNotEmpty())
                c.push_back(juce::jlimit(0, DR_NPATTERNS - 1, s.getIntValue()));
        const int bars = juce::jlimit(1, DR_NPATTERNS, (int)c.size());
        if (c.empty()) chain_.assign(1, 0);
        else chain_.assign(c.begin(), c.begin() + bars);          // Finding D6
        juce::StringArray names;
        names.addLines(drum.getProperty("padNames", "").toString());
        for (int i = 0; i < DR_NPADS && i < names.size(); ++i)
            padNames_[(size_t)i] = names[i];
        selectedPad_ = juce::jlimit(0, DR_NPADS - 1, (int)drum.getProperty("selectedPad", 0));
        editPattern_ = juce::jlimit(0, DR_NPATTERNS - 1, (int)drum.getProperty("editPattern", 0));
        pushCmd(CmdSelect, selectedPad_, 0);
    }
    // Sequence automation lanes (absent = none, also for legacy states).
    automation_.clear();
    automationHistory_.clear();
    if (drum.isValid() && drum.hasProperty("automation")) {
        std::vector<fable::AutoLane> restored;
        if (fable::automationFromVar(juce::JSON::parse(drum.getProperty("automation").toString()), restored, fable::Machine::DR1))
            automation_ = std::move(restored);
    }
    shareSeqState();

    // 3. Parameters last (their table indices now resolve).
    if (params.isValid()) {
        const auto& info = drumParamInfo();
        sanitizeParameterState(params, info);
        std::unordered_map<std::string, float> saved;
        collectParameterState(params, saved);
        apvts.replaceState(params);
        // Pre-per-pad DR-1 states stored one top-level fx.* chain. Preserve
        // their sound by broadcasting each legacy value to pads that do not
        // already carry an explicit pad<i>.fx.* value (mixed/new states win).
        for (const auto& [legacyId, value] : saved) {
            const int field = legacyDrumFxField(legacyId);
            if (field < 0) continue;
            for (int pad = 0; pad < DR_NPADS; ++pad) {
                const auto& d = info[(size_t)dpid(pad, field)];
                if (saved.find(d.pid) != saved.end()) continue;
                const float clean = std::isfinite(value)
                    ? juce::jlimit(d.min, d.max, value) : d.def;
                if (auto* parameter = apvts.getParameter(d.pid))
                    parameter->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, parameter->convertTo0to1(clean)));
            }
        }
    }

    selectionBroadcaster.sendChangeMessage();
}

// ---- editor -------------------------------------------------------------------

juce::AudioProcessorEditor* DrumAudioProcessor::createEditor() {
    return new DrumEditor(*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() {
    return new DrumAudioProcessor();
}
