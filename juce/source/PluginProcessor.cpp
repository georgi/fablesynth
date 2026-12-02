#include "seq/AutomationCodec.h"
#include "seq/SequenceRhythmCodec.h"
#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "ui/ArpCodec.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>

using namespace fable;

fable::FableAgent& FableAudioProcessor::getAgent() {
    if (!agent_) {
        const auto& info = paramInfo();
        juce::StringArray presetNames;
        for (const auto& preset : factoryPresets()) presetNames.add(juce::String(preset.name));
        agent_ = fable::makeApvtsAgent(*this, apvts, info.data(), info.size(), agentStateGeneration_, [this, presetNames](codeact::Snapshot& snapshot) {
            snapshot.audio = fable::agentAudioMeasurements(agentOutputMeter_.snapshot(), "Final main output after device FX/output processing");
            juce::Array<codeact::Json> effects;
            effects.add(fable::agentFxMeters(fxTelemetry(), "instrument"));
            snapshot.meters = fable::agentMeterObservations(snapshot.audio, effects);
            snapshot.references = fable::agentPresetReferences("WT-1", presetNames, getCurrentProgram());
        });
    }
    return *agent_;
}


FableAudioProcessor::FableAudioProcessor()
    : juce::AudioProcessor(BusesProperties().withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      apvts(*this, nullptr, "PARAMS", createLayout()) {
    // Cache raw atomic pointers, indexed by the engine's flat parameter id.
    const auto& info = paramInfo();
    for (size_t i = 0; i < (size_t)NUM_PARAMS; ++i)
        rawParams[i] = apvts.getRawParameterValue(info[i].pid);
    // Procedural wavetables are sample-rate independent and immutable: share
    // one process-wide build across every instance (finding J5).
    tables = fable::sharedFactoryTables();
}

FableAudioProcessor::~FableAudioProcessor() {
    tableReclaimer_.stopTimer();
}

// Build the APVTS layout from the single canonical descriptor table, using the
// exact same value<->norm mapping as the web app so curves are identical.
juce::AudioProcessorValueTreeState::ParameterLayout FableAudioProcessor::createLayout() {
    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    for (const auto& d : paramInfo()) {
        const int version = d.id >= OSCA_WARP ? 4 : d.id >= FXCOMP_ATT ? 3 : d.id >= FXOTT_ON ? 2 : 1;
        juce::ParameterID pid(d.pid, version);
        // Host-facing name MUST be unique: repeated blocks share short labels
        // (both LFOs are "SHAPE"/"RATE", both oscs "POS", etc.). A DAW that keys
        // automation / MIDI-learn / its generic editor by name would otherwise
        // alias them (move one "SHAPE" -> both move). Derive a unique name from
        // the id; the plugin's own UI still uses the short ParamInfo.label.
        juce::String name = juce::String(d.pid).replaceCharacter('.', ' ').toUpperCase();
        if (d.kind == Kind::Bool) {
            layout.add(std::make_unique<juce::AudioParameterBool>(pid, name, d.def != 0.0f));
        } else if (d.kind == Kind::Enum) {
            juce::StringArray choices;
            for (const auto& s : *d.options) choices.add(s);
            layout.add(std::make_unique<juce::AudioParameterChoice>(pid, name, choices, (int)d.def));
        } else {
            // Custom range whose 0..1 mapping matches normToValue / valueToNorm.
            ParamInfo info = d;
            juce::NormalisableRange<float> range(
                d.min, d.max,
                [info](float, float, float n) { return normToValue(info, n); },
                [info](float, float, float v) { return valueToNorm(info, v); });
            if (d.curve == Curve::Int) range.interval = 1.0f;
            // Editor data (drawn LFO points) stays out of the host's automation list.
            layout.add(std::make_unique<juce::AudioParameterFloat>(pid, name, range, d.def,
                juce::AudioParameterFloatAttributes().withAutomatable(!d.hidden)));
        }
    }
    return layout;
}

void FableAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock) {
    agentOutputMeter_.prepare(sampleRate, getMainBusNumOutputChannels());
    engine.prepare(sampleRate);
    automationTelemetry_.clear();
    arpInput_.clear(); arpInput_.set(arpSettings_); applyArp();
    rebuildEngineTables();
    fx.prepare(sampleRate);
    const int latency = std::max(0, fx.latencySamples());
    setLatencySamples(latency);
    // Pre-allocate latency-preserving bypass dry delay line and 7 ms ramp.
    bypassDelayLen_ = latency;
    const size_t dlCap = (size_t)std::max(1, latency);
    bypassDelayL_.assign(dlCap, 0.0f);
    bypassDelayR_.assign(dlCap, 0.0f);
    bypassDelayW_ = 0;
    bypassWet_ = 1.0f;
    bypassStep_ = 1.0f / (float)std::max(1, (int)std::round(0.007 * std::max(1.0, sampleRate)));
    // Pre-size the render scratch generously; processBlock never allocates on
    // the audio thread — oversized host blocks are rendered in chunks instead.
    const int scratchCap = std::max(samplesPerBlock, 8192);
    scratchR.setSize(1, scratchCap);
    bypassDryScratch_.setSize(2, scratchCap);
    currentSr.store(sampleRate, std::memory_order_relaxed);
    prepared = true;
    // Re-sync all sequencer content into the (possibly reset) engine.
    ++patternsRev_;
    ++chainRev_;
    ++rhythmRev_;
    shareAutomation();
}

void FableAudioProcessor::reset() {
    engine.reset();
    fx.reset();
    std::fill(bypassDelayL_.begin(), bypassDelayL_.end(), 0.0f);
    std::fill(bypassDelayR_.begin(), bypassDelayR_.end(), 0.0f);
    bypassDelayW_ = 0;
    agentOutputMeter_.reset();
    automationTelemetry_.clear();
    voiceCount.store(0, std::memory_order_relaxed);
    midiGlow.store(0, std::memory_order_relaxed);
    vizPosA.store(-1.0f, std::memory_order_relaxed);
    vizPosB.store(-1.0f, std::memory_order_relaxed);
    liveModAny_.store(false, std::memory_order_relaxed);
    for (auto& s : scopeBuf) s.store(0.0f, std::memory_order_relaxed);
    scopeW.store(0, std::memory_order_release);
}

// ---- note sequencer bridge (message thread) --------------------------------

void FableAudioProcessor::pushCmd(int type) {
    int s1, sz1, s2, sz2;
    cmdFifo_.prepareToWrite(1, s1, sz1, s2, sz2);
    if (sz1 > 0)      cmds_[(size_t)s1] = type;
    else if (sz2 > 0) cmds_[(size_t)s2] = type;
    cmdFifo_.finishedWrite(sz1 + sz2);
}

void FableAudioProcessor::publishSeqSnapshot() {
    auto& snap = seqSnapshots_[seqWrite_];
    std::copy(patterns_.begin(), patterns_.end(), snap.patterns.begin());
    snap.chainSize = juce::jlimit(1, fable::SEQ_NPATTERNS, (int)chain_.size());
    for (int i = 0; i < snap.chainSize; ++i)
        snap.chain[(size_t)i] = chain_[(size_t)i];
    snap.rhythm = seqRhythm_;
    // Message thread only: any previous AutoBank refcount drop happens here,
    // never on the audio thread (which only reads snap.automation.get()).
    snap.automation = compiledAuto_;
    snap.patternsRev = patternsRev_;
    snap.chainRev = chainRev_;
    snap.rhythmRev = rhythmRev_;
    snap.autoRev = autoRev_;
    seqWrite_ = seqMiddle_.exchange(seqWrite_ | kSeqDirty, std::memory_order_acq_rel) & ~kSeqDirty;
}

void FableAudioProcessor::shareAutomation() {
    auto bank = std::make_shared<AutoBank>();
    compileAutomation(*bank, automation_, (int)chain_.size(), nullptr, Machine::WT1);
    compiledAuto_ = std::move(bank);
    ++autoRev_;
    publishSeqSnapshot();
}
void FableAudioProcessor::setSequenceAutomation(const std::vector<AutoLane>& lanes,bool history) {
    if (!validateAutomation(lanes,Machine::WT1)) return;
    if (history) pushAutomationUndo();
    automation_=lanes; shareAutomation();
}
void FableAudioProcessor::undoAutomation() {
    std::vector<AutoLane> restored;
    if (automationHistory_.undo(automation_,restored)) setSequenceAutomation(restored,false);
}
void FableAudioProcessor::redoAutomation() {
    std::vector<AutoLane> restored;
    if (automationHistory_.redo(automation_,restored)) setSequenceAutomation(restored,false);
}

void FableAudioProcessor::setSeqPlaying(bool on) {
    pushCmd(on ? CmdPlay : CmdStop);
    seqPlaying_.store(on, std::memory_order_relaxed); // optimistic; processBlock republishes the engine's state
}

// Publish message-thread sequencer content into the lock-free triple buffer.
void FableAudioProcessor::shareSeqState(bool patterns, bool chain) {
    if (patterns) ++patternsRev_;
    if (chain)    ++chainRev_;
    if (patterns || chain) publishSeqSnapshot();
}

void FableAudioProcessor::setSequenceRhythm(const fable::SequenceRhythm& r, bool markEdited) {
    if (!fable::validSequenceRhythm(r)) return;
    if (markEdited) programDirty_.markEdited();
    seqRhythm_ = r;
    ++rhythmRev_;
    publishSeqSnapshot();
}

fable::NoteSeqStep FableAudioProcessor::getSeqStep(int pattern, int step) const {
    if (pattern < 0 || pattern >= fable::SEQ_NPATTERNS || step < 0 || step >= fable::SEQ_STEPS)
        return {};
    return fable::getNoteSeqStep(patterns_.data(), pattern, step);
}

void FableAudioProcessor::setSeqStep(int pattern, int step, const fable::NoteSeqStep& s) {
    if (pattern < 0 || pattern >= fable::SEQ_NPATTERNS || step < 0 || step >= fable::SEQ_STEPS)
        return;
    fable::setNoteSeqStep(patterns_.data(), pattern, step, s);
    programDirty_.markEdited();
    shareSeqState(true, false);
}

void FableAudioProcessor::setChain(std::vector<int> c) {
    const int bars = juce::jlimit(1, fable::SEQ_NPATTERNS, (int)c.size());
    chain_.resize((size_t)bars);
    std::iota(chain_.begin(), chain_.end(), 0);
    programDirty_.markEdited();
    shareSeqState(false, true);
    shareAutomation();
}

void FableAudioProcessor::setEditPattern(int p) {
    editPattern_ = juce::jlimit(0, fable::SEQ_NPATTERNS - 1, p);
}

// ---- table addressing & user-table management (message thread) ----
const fable::GeneratedTable* FableAudioProcessor::tableAt(int idx) const {
    if (idx < 0) return nullptr;
    if (idx < (int)tables.size()) return tables[(size_t)idx].get();
    int u = idx - (int)tables.size();
    if (u < (int)userTables.size()) return userTables[(size_t)u].table.get();
    return nullptr; // empty user slot
}

juce::String FableAudioProcessor::tableName(int idx) const {
    if (idx >= 0 && idx < (int)fable::tableSlotNames().size())
        if (idx < (int)tables.size())
            return juce::String(fable::TABLE_NAMES[(size_t)idx]);
    int u = idx - (int)tables.size();
    if (u >= 0 && u < (int)userTables.size())
        return juce::String(userTables[(size_t)u].name);
    if (idx >= 0 && idx < (int)fable::tableSlotNames().size())
        return juce::String(fable::tableSlotNames()[(size_t)idx]); // empty "USER n"
    return "-";
}

void FableAudioProcessor::rebuildEngineTables() {
    tablesGen.fetch_add(1, std::memory_order_relaxed);
    std::vector<fable::TablePtr> all;
    all.reserve(tables.size() + userTables.size());
    for (const auto& t : tables) all.push_back(t);
    for (const auto& u : userTables) all.push_back(u.table);
    engine.setTables(std::move(all)); // lock-free publish; shares data, copies nothing
    if (engine.retiredTableSetCount() > 0 && juce::MessageManager::getInstanceWithoutCreating() != nullptr)
        tableReclaimer_.startTimer(100);
}

int FableAudioProcessor::addUserTable(fable::UserTable table) {
    if ((int)userTables.size() >= fable::MAX_USER_TABLES) return -1;
    userTables.push_back(std::move(table));
    rebuildEngineTables();
    return (int)tables.size() + (int)userTables.size() - 1;
}

void FableAudioProcessor::deleteUserTable(int poolIndex) {
    if (poolIndex < 0 || poolIndex >= (int)userTables.size()) return;
    userTables.erase(userTables.begin() + poolIndex);
    // Imported-preset slots shift with the pool.
    importedSlots_.erase(std::remove(importedSlots_.begin(), importedSlots_.end(), poolIndex), importedSlots_.end());
    for (auto& s : importedSlots_) if (s > poolIndex) --s;
    rebuildEngineTables();
    // Repair oscillator TABLE references around the removed slot (mirrors the web).
    const int removed = (int)tables.size() + poolIndex;
    for (const char* id : {"oscA.table", "oscB.table"}) {
        if (auto* p = apvts.getParameter(id)) {
            int v = (int)std::round(p->convertFrom0to1(p->getValue()));
            int nv = v == removed ? 0 : (v > removed ? v - 1 : v);
            if (nv != v) p->setValueNotifyingHost(p->convertTo0to1((float)nv));
        }
    }
}

void FableAudioProcessor::renameUserTable(int poolIndex, std::string name) {
    if (poolIndex < 0 || poolIndex >= (int)userTables.size()) return;
    juce::String s = juce::String(name).trim().toUpperCase();
    if (s.isEmpty()) s = "USER";
    userTables[(size_t)poolIndex].name = s.substring(0, 14).toStdString();
}

void FableAudioProcessor::updateUserTable(int poolIndex, fable::UserTable u) {
    if (poolIndex < 0 || poolIndex >= (int)userTables.size()) return;
    // In-place replace keeps the pool index (and thus the combined .table index
    // every oscillator/preset references) stable — unlike delete+add.
    userTables[(size_t)poolIndex] = std::move(u);
    rebuildEngineTables();
}

int FableAudioProcessor::duplicateUserTable(int poolIndex) {
    if (poolIndex < 0 || poolIndex >= (int)userTables.size()) return -1;
    const auto& src = userTables[(size_t)poolIndex];
    std::vector<std::vector<float>> frames;
    for (int f = 0; f < src.frames; ++f) {
        const auto first = (std::vector<float>::difference_type)((size_t)f * fable::SIZE);
        const auto last = (std::vector<float>::difference_type)((size_t)(f + 1) * fable::SIZE);
        frames.emplace_back(src.wave.begin() + first, src.wave.begin() + last);
    }
    std::string nm = (src.name + " COPY").substr(0, 14);
    return addUserTable(fable::makeUserTable(nm, frames));
}

int FableAudioProcessor::duplicateFactoryTable(int factoryIndex) {
    if (factoryIndex < 0 || factoryIndex >= (int)tables.size()) return -1;
    auto frames = fable::framesFromGenerated(*tables[(size_t)factoryIndex]);
    std::string nm = (tables[(size_t)factoryIndex]->name + " COPY").substr(0, 14);
    return addUserTable(fable::makeUserTable(nm, frames));
}

void FableAudioProcessor::readScope(float* dst, int n) const {
    if (dst == nullptr || n <= 0) return;
    int w = scopeW.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        dst[i] = scopeBuf[(size_t)((w - n + i) & (kScopeSize - 1))].load(std::memory_order_relaxed);
}

bool FableAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const {
    auto out = layouts.getMainOutputChannelSet();
    return out == juce::AudioChannelSet::stereo() || out == juce::AudioChannelSet::mono();
}

void FableAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) {
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    const int numCh = buffer.getNumChannels();
    if (n <= 0 || numCh <= 0) return;
    // Clear any extra output channels beyond stereo.
    for (int ch = 2; ch < numCh; ++ch)
        buffer.clear(ch, 0, n);
    if (scratchR.getNumSamples() <= 0 || bypassDryScratch_.getNumSamples() <= 0) {
        buffer.clear();
        return;
    }

    // Pull current parameter values into the engine's automation TARGETS
    // (audio-thread safe). Finding J1: the engine smooths each continuous
    // parameter toward its target once per 128-sample render chunk, so an
    // automated cutoff no longer steps once per host block; the FX chain does
    // the same for its own coefficients, so it still takes the raw targets.
    auto& p = engine.paramTargets();
    for (size_t i = 0; i < (size_t)NUM_PARAMS; ++i)
        if (rawParams[i]) {
            const float value = rawParams[i]->load(std::memory_order_relaxed);
            if (!engine.holdAutomatedParam((int)i, value)) p[i] = value;
        }
    // Push host tempo + transport for LFO sync and downbeat phase-locking
    // (fallbacks when the host provides nothing: 120 BPM, position 0, stopped).
    // Sequencer host sync (BL-1 conventions): a reported tempo overrides
    // seq.bpm; a rolling transport that also reports song position slaves the
    // sequencer to the playhead (steps derive from ppq). Without ppq (or
    // stopped) the internal play control drives the clock.
    double bpm = 120.0, ppq = 0.0;
    bool playing = false, synced = false, hasPpq = false;
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition()) {
            if (auto b = pos->getBpm()) { bpm = *b; synced = bpm > 0; }
            if (auto q = pos->getPpqPosition()) { ppq = *q; hasPpq = true; }
            playing = pos->getIsPlaying();
        }
    engine.setBpm(bpm);
    engine.setTransport(ppq, playing);
    engine.setBpmOverride(synced ? bpm : 0.0);
    engine.setSeqEnabled(seqEnabled_.load(std::memory_order_relaxed));
    engine.setSeqHostTransport(ppq, synced ? bpm : 120.0,
                               playing && hasPpq && synced);
    // WT-1's synced tape echo follows the same effective tempo as the web
    // worklet: host tempo when available, otherwise seq.bpm.
    const double fxBpm = synced ? bpm : std::max(1.0, (double)p[SEQ_BPM]);
    fx.setParams(p, fxBpm);
    fx.setTransport(ppq, playing && hasPpq); // LAB GLITCH grid follows the host beat
    hostBpm.store((float)bpm, std::memory_order_relaxed);
    hostPpq.store(ppq, std::memory_order_relaxed);
    hostPlaying.store(playing, std::memory_order_relaxed);
    hostSynced_.store(synced, std::memory_order_relaxed);
    hostSeqBpm_.store(synced ? bpm : 0.0, std::memory_order_relaxed);

    ArpSettings arpUpdate;
    if (arpMailbox_.consume(arpUpdate, arpVersion_)) {
        if (arpUpdate.enabled != arpInput_.settings.enabled || arpUpdate.keys != arpInput_.settings.keys) engine.panic();
        arpInput_.set(arpUpdate); applyArp();
    }
    // Drain the UI command FIFO (sequencer transport / panic).
    {
        int s1, sz1, s2, sz2;
        cmdFifo_.prepareToRead(cmdFifo_.getNumReady(), s1, sz1, s2, sz2);
        auto run = [&](int start, int count) {
            for (int i = 0; i < count; ++i) {
                const int cmd = cmds_[(size_t)(start + i)];
                if (cmd >= CmdAuditionOn) {
                    const bool on = cmd < CmdAuditionOff;
                    const int note = cmd - (on ? CmdAuditionOn : CmdAuditionOff);
                    if (on) engine.noteOn(note, .8); else engine.noteOff(note);
                    continue;
                }
                if (cmd >= CmdArpKeyOn) {
                    const bool on = cmd < CmdArpKeyOff;
                    const int note = cmd - (on ? CmdArpKeyOn : CmdArpKeyOff);
                    if (arpInput_.key(note, on)) applyArp();
                    else if (on) engine.noteOn(note, .8); else engine.noteOff(note);
                    continue;
                }
                switch (cmd) {
                    case CmdPlay:  engine.seqPlay();  break;
                    case CmdStop:  engine.seqStop();  break;
                    case CmdPanic: engine.panic(); arpInput_.clear(); applyArp(); break;
                    case CmdArpClear: arpInput_.clear(); applyArp(); break;
                }
            }
        };
        run(s1, sz1); run(s2, sz2);
        cmdFifo_.finishedRead(sz1 + sz2);
    }

    // Lock-free triple-buffer consume of message-thread sequencer edits.
    if (seqMiddle_.load(std::memory_order_acquire) & kSeqDirty) {
        seqRead_ = seqMiddle_.exchange(seqRead_, std::memory_order_acq_rel) & ~kSeqDirty;
        const auto& snap = seqSnapshots_[seqRead_];
        if (snap.patternsRev != appliedPatternsRev_) {
            engine.setSeqPatterns(snap.patterns.data(), (int)snap.patterns.size());
            appliedPatternsRev_ = snap.patternsRev;
        }
        if (snap.chainRev != appliedChainRev_) {
            engine.setSeqChain(snap.chain.data(), snap.chainSize);
            appliedChainRev_ = snap.chainRev;
            applyArp(); // a chord track spans the sequence length
        }
        if (snap.autoRev != appliedAutoRev_) {
            engine.setSequenceAutomation(snap.automation.get());
            appliedAutoRev_ = snap.autoRev;
        }
        if (snap.rhythmRev != appliedRhythmRev_) {
            engine.setSequenceRhythm(snap.rhythm);
            appliedRhythmRev_ = snap.rhythmRev;
        }
    }

    // Sample-accurate MIDI: render engine+FX up to each event's offset, apply
    // the event, continue. FX state is continuous, so per-segment processing is
    // equivalent to one full-block pass. Segments are capped at the scratch
    // capacity so an oversized host block never allocates on the audio thread.
    const bool stereo = numCh > 1;
    float* L = buffer.getWritePointer(0);
    float* R = stereo ? buffer.getWritePointer(1) : scratchR.getWritePointer(0);
    float* dryL = bypassDryScratch_.getWritePointer(0);
    float* dryR = bypassDryScratch_.getWritePointer(1);
    const int cap = std::min(scratchR.getNumSamples(), bypassDryScratch_.getNumSamples());
    int pos = 0;
    auto renderTo = [&](int end) {
        while (pos < end) {
            const int len = std::min(end - pos, engine.hasSequenceAutomation() || engine.hasClipAutomation() ? std::min(128, cap) : cap);
            float* l = L + pos;
            float* r = stereo ? R + pos : R; // mono: scratch reused per chunk
            // Continuously populate the latency-preserving dry delay line so a
            // subsequent host bypass transition stays aligned and click-free.
            const bool fading = bypassWet_ < 1.0f;
            if (fading) {
                for (int i = 0; i < len; ++i)
                    stepBypassDelay(l[i], stereo ? r[i] : l[i], dryL[i], dryR[i]);
            } else if (bypassDelayLen_ > 0) {
                float dL = 0.0f, dR = 0.0f;
                for (int i = 0; i < len; ++i)
                    stepBypassDelay(l[i], stereo ? r[i] : l[i], dL, dR);
            }
            engine.render(l, r, len); // summed (pre-FX) voice mix
            if (engine.hasSequenceAutomation() || engine.takeAutomationFxDirty()) fx.setParams(engine.params(), fxBpm);
            fx.setMod(engine.fxMod()); // routes to the FX destinations
            fx.process(l, r, len);
            if (!stereo) { // mono out: downmix (engine is stereo)
                juce::FloatVectorOperations::add(l, r, len);
                juce::FloatVectorOperations::multiply(l, 0.5f, len);
            }
            if (fading) {
                for (int i = 0; i < len; ++i) {
                    bypassWet_ = std::min(1.0f, bypassWet_ + bypassStep_);
                    l[i] = dryL[i] + bypassWet_ * (l[i] - dryL[i]);
                    if (stereo) r[i] = dryR[i] + bypassWet_ * (r[i] - dryR[i]);
                }
            }
            pos += len;
        }
    };
    for (const auto meta : midi) {
        renderTo(juce::jlimit(0, n, meta.samplePosition));
        const auto m = meta.getMessage();
        if (m.isNoteOn()) {
            if (arpInput_.key(m.getNoteNumber(), true)) applyArp();
            else engine.noteOn(m.getNoteNumber(), m.getFloatVelocity());
            midiGlow.store(20, std::memory_order_relaxed);
        } else if (m.isNoteOff()) {
            if (arpInput_.key(m.getNoteNumber(), false)) applyArp();
            else engine.noteOff(m.getNoteNumber());
        }
        else if (m.isAllSoundOff()) { engine.panic(); arpInput_.clear(); applyArp(); }
        else if (m.isAllNotesOff()) { engine.allNotesOff(); arpInput_.clear(); applyArp(); }
        else if (m.isController() && m.getControllerNumber() == 64) { engine.sustainPedal(m.getControllerValue() >= 64); }
        else if (m.isPitchWheel()) { engine.pitchBend((m.getPitchWheelValue() - 8192) / 8192.0 * 2.0); midiGlow.store(20, std::memory_order_relaxed); }
        // MOD WHL / AFTERTCH sources are parameters (Serum style): write the
        // raw value so the next block's parameter pull keeps it.
        else if (m.isController() && m.getControllerNumber() == 1) setPerformanceParam(PERF_MODWHEEL, (float)m.getControllerValue() / 127.0f);
        else if (m.isChannelPressure()) setPerformanceParam(PERF_AFTERTOUCH, (float)m.getChannelPressureValue() / 127.0f);
    }
    renderTo(n);

    automationTelemetry_.publish(engine);
    for (int i=0;i<2;++i) liveFilterCut_[(size_t)i].store((float)engine.vizCut[i],std::memory_order_relaxed);

    // Publish the live modulated wavetable positions for the editor.
    vizPosA.store((float)engine.vizA, std::memory_order_relaxed);
    vizPosB.store((float)engine.vizB, std::memory_order_relaxed);

    // Publish the viz voice's per-destination route sums for the knob live dots.
    for (int d = 1; d < fable::NUM_MOD_DESTS; ++d)
        liveMod_[(size_t)d].store((float)engine.vizMod[d], std::memory_order_relaxed);
    liveModAny_.store(engine.vizModAny, std::memory_order_relaxed);

    // Publish sequencer transport feedback for the editor.
    curStep_.store(engine.seqCurrentStep(), std::memory_order_relaxed);
    curPattern_.store(engine.seqCurrentPattern(), std::memory_order_relaxed);
    const double autoSteps=playing && hasPpq && synced
        ? std::max(0.0,ppq+n*bpm/(60*currentSr.load(std::memory_order_relaxed)))*4
        : engine.sequenceAutomationSteps();
    automationSteps_.store(autoSteps,std::memory_order_relaxed);
    seqPlaying_.store(engine.seqIsPlaying(), std::memory_order_relaxed);

    // HUD feeds: voice count, MIDI led decay, and the post-FX scope ring buffer.
    voiceCount.store(engine.vizActive, std::memory_order_relaxed);
    if (int g = midiGlow.load(std::memory_order_relaxed); g > 0) midiGlow.store(g - 1, std::memory_order_relaxed);
    {
        const float* l0 = buffer.getReadPointer(0);
        const float* r0 = numCh > 1 ? buffer.getReadPointer(1) : l0;
        int w = scopeW.load(std::memory_order_relaxed);
        for (int i = 0; i < n; ++i)
            scopeBuf[(size_t)((w + i) & (kScopeSize - 1))].store(0.5f * (l0[i] + r0[i]), std::memory_order_relaxed);
        scopeW.store(w + n, std::memory_order_release);
        outputTap_->write(l0, r0, n);
    }
    // Fixed-window measurement of the actual final output. No allocation or locking.
    const float* meterChannels[2] { numCh > 0 ? buffer.getReadPointer(0) : nullptr,
        numCh > 1 ? buffer.getReadPointer(1) : nullptr };
    agentOutputMeter_.process(meterChannels, std::min(numCh, 2), n);
}

void FableAudioProcessor::processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& /*midi*/) {
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    const int numCh = buffer.getNumChannels();
    if (n <= 0 || numCh <= 0) return;
    for (int ch = 2; ch < numCh; ++ch)
        buffer.clear(ch, 0, n);

    const bool stereo = numCh > 1;
    float* L = buffer.getWritePointer(0);
    float* R = stereo ? buffer.getWritePointer(1) : nullptr;

    // Smooth 7 ms fade-out from active wet -> latency-aligned dry when bypass engages.
    if (bypassWet_ > 0.0f && scratchR.getNumSamples() > 0 && bypassDryScratch_.getNumSamples() > 0) {
        float* scrR = scratchR.getWritePointer(0);
        float* dryL = bypassDryScratch_.getWritePointer(0);
        float* dryR = bypassDryScratch_.getWritePointer(1);
        const int cap = std::min(scratchR.getNumSamples(), bypassDryScratch_.getNumSamples());
        int pos = 0;
        while (pos < n) {
            const int len = std::min(n - pos, cap);
            float* l = L + pos;
            float* r = stereo ? R + pos : scrR;
            for (int i = 0; i < len; ++i)
                stepBypassDelay(l[i], stereo ? r[i] : l[i], dryL[i], dryR[i]);
            if (bypassWet_ > 0.0f) {
                engine.render(l, r, len);
                fx.setMod(engine.fxMod());
                fx.process(l, r, len);
                if (!stereo) {
                    juce::FloatVectorOperations::add(l, r, len);
                    juce::FloatVectorOperations::multiply(l, 0.5f, len);
                }
                for (int i = 0; i < len; ++i) {
                    bypassWet_ = std::max(0.0f, bypassWet_ - bypassStep_);
                    l[i] = dryL[i] + bypassWet_ * (l[i] - dryL[i]);
                    if (stereo) r[i] = dryR[i] + bypassWet_ * (r[i] - dryR[i]);
                }
            } else {
                std::memcpy(l, dryL, (size_t)len * sizeof(float));
                if (stereo) std::memcpy(r, dryR, (size_t)len * sizeof(float));
            }
            pos += len;
        }
        return;
    }

    // Steady-state bypassed: latency-aligned dry passthrough (keeps PDC constant).
    if (bypassDelayLen_ > 0) {
        for (int i = 0; i < n; ++i) {
            float dL = 0.0f, dR = 0.0f;
            stepBypassDelay(L[i], stereo ? R[i] : L[i], dL, dR);
            L[i] = dL;
            if (stereo) R[i] = dR;
        }
    }
}

bool FableAudioProcessor::loadImportedPreset(const juce::String& key, const std::vector<std::pair<std::string, float>>& params,
                                             const std::vector<fable::UserTable>& presetTables, juce::String& error) {
    // Reserve enough pool slots: reuse this feature's slots, then append.
    const int spare = fable::MAX_USER_TABLES - (int)userTables.size();
    const int missing = (int)presetTables.size() - (int)importedSlots_.size();
    if (missing > spare) {
        error = "The user wavetable pool is full. Delete " + juce::String(missing - spare) + " user table(s) first.";
        return false;
    }
    for (size_t k = 0; k < presetTables.size(); ++k) {
        if (k < importedSlots_.size()) updateUserTable(importedSlots_[k], presetTables[k]);
        else importedSlots_.push_back(addUserTable(presetTables[k]) - (int)tables.size());
    }
    agentStateGeneration_.fetch_add(1);
    fui::ProgramDirtyTracker::LoadScope loading(programDirty_);
    ParamArray pv = defaultParams();
    for (const auto& [id, value] : params) {
        const int i = idFromString(id);
        if (i < 0) continue;
        float v = value;
        // Preset table k (index 6 + k) -> its pool slot.
        if ((i == paramIndex(OSCA_BASE, OSC_TABLE) || i == paramIndex(OSCB_BASE, OSC_TABLE)) && v >= (float)tables.size()) {
            const auto k = (size_t)std::lround(v) - tables.size();
            v = k < presetTables.size() ? (float)(tables.size() + (size_t)importedSlots_[k]) : 0.0f;
        }
        pv[(size_t)i] = v;
    }
    const auto& info = paramInfo();
    for (size_t i = 0; i < (size_t)NUM_PARAMS; ++i)
        if (auto* param = apvts.getParameter(info[i].pid)) {
            const auto& d = info[i];
            const float norm = (d.kind == Kind::Bool) ? (pv[i] != 0.0f ? 1.0f : 0.0f)
                             : (d.kind == Kind::Enum) ? param->convertTo0to1(pv[i])
                             : valueToNorm(d, pv[i]);
            param->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, norm));
        }
    importedKey_ = key;
    return true;
}

void FableAudioProcessor::setCurrentProgram(int index) {
    agentStateGeneration_.fetch_add(1);
    if (index < 0 || index >= (int)factoryPresets().size()) return;
    currentProgram = index;
    importedKey_.clear();
    fui::ProgramDirtyTracker::LoadScope loading(programDirty_);
    // Apply preset values onto the APVTS so the host + UI reflect them.
    ParamArray pv = applyPreset(factoryPresets()[(size_t)index]);
    const auto& info = paramInfo();
    for (size_t i = 0; i < (size_t)NUM_PARAMS; ++i) {
        if (auto* param = apvts.getParameter(info[i].pid)) {
            const auto& d = info[i];
            float norm = (d.kind == Kind::Bool) ? (pv[i] != 0.0f ? 1.0f : 0.0f)
                       : (d.kind == Kind::Enum) ? param->convertTo0to1(pv[i])
                       : valueToNorm(d, pv[i]);
            param->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, norm));
        }
    }
}

std::vector<float> FableAudioProcessor::captureParamValues() {
    return fui::readAllParams(apvts, paramInfo());
}

void FableAudioProcessor::restoreSound(int program, const std::vector<float>& values, bool dirty) {
    agentStateGeneration_.fetch_add(1);
    if (program >= 0 && program < (int)factoryPresets().size()) currentProgram = program;
    {
        fui::ProgramDirtyTracker::LoadScope loading(programDirty_);
        fui::writeAllParams(apvts, paramInfo(), values);
    }
    programDirty_.setDirty(dirty);
}

void FableAudioProcessor::auditionNote(int note, bool on) {
    if (note >= 0 && note < 128) pushCmd((on ? CmdAuditionOn : CmdAuditionOff) + note);
}

const juce::String FableAudioProcessor::getProgramName(int index) {
    if (index < 0 || index >= (int)factoryPresets().size()) return {};
    return factoryPresets()[(size_t)index].name;
}

// ---- standalone WT UI model ----------------------------------------------
fui::ParameterSource StandaloneWtUiModel::parameters() {
    const auto& info = fable::paramInfo();
    auto source = fui::ParameterSource::fromApvts(proc.apvts, info.data(), info.size());
    // Feed the knob live-mod dots from the processor's per-destination atomics.
    source.setLiveEffectiveLookup([&p=proc](const juce::String& id){ return p.liveFilterCut(id); });
    source.setLiveModLookup([&p = proc](int dest) { return p.getLiveMod(dest); });
    source.setLiveAutomationLookup([&p=proc](const juce::String& id){ return p.liveAutomation(id); });
    return source;
}
bool StandaloneWtUiModel::programDirty() const { return proc.isProgramDirty(); }
int StandaloneWtUiModel::currentProgram() const { return proc.getCurrentProgram(); }
int StandaloneWtUiModel::numPrograms() const { return proc.getNumPrograms(); }
juce::String StandaloneWtUiModel::programName(int i) const { return proc.getProgramName(i); }
void StandaloneWtUiModel::selectProgram(int i) { proc.setCurrentProgram(i); }
int StandaloneWtUiModel::numTables() const { return proc.numTables(); }
const fable::GeneratedTable* StandaloneWtUiModel::tableAt(int i) const { return proc.tableAt(i); }
juce::String StandaloneWtUiModel::tableName(int i) const { return proc.tableName(i); }
int StandaloneWtUiModel::tablesGeneration() const { return proc.getTablesGeneration(); }
float StandaloneWtUiModel::vizPosition(int i) const { return proc.getVizPos(i); }
int StandaloneWtUiModel::voiceCount() const { return proc.getVoiceCount(); }
bool StandaloneWtUiModel::midiActive() const { return proc.getMidiActive(); }
double StandaloneWtUiModel::sampleRate() const { return proc.getCurrentSr(); }
void StandaloneWtUiModel::readScope(float* d, int n) const { proc.readScope(d, n); }
bool StandaloneWtUiModel::hostSynced() const { return proc.isHostSynced(); }
double StandaloneWtUiModel::hostBpm() const { return proc.getHostBpm(); }
bool StandaloneWtUiModel::sequencerPlaying() const { return proc.isSeqPlaying(); }
void StandaloneWtUiModel::setSequencerPlaying(bool on) { proc.setSeqPlaying(on); }
int StandaloneWtUiModel::currentStep() const { return proc.getCurrentStep(); }
int StandaloneWtUiModel::currentPattern() const { return proc.getCurrentPattern(); }
int StandaloneWtUiModel::editPattern() const { return proc.getEditPattern(); }
void StandaloneWtUiModel::setEditPattern(int i) { proc.setEditPattern(i); }
fable::NoteSeqStep StandaloneWtUiModel::sequenceStep(int p, int s) const { return proc.getSeqStep(p, s); }
void StandaloneWtUiModel::setSequenceStep(int p, int s, const fable::NoteSeqStep& v) { proc.setSeqStep(p, s, v); }
const std::vector<int>& StandaloneWtUiModel::chain() const { return proc.getChain(); }
void StandaloneWtUiModel::setChain(std::vector<int> v) { proc.setChain(std::move(v)); }
const std::vector<fable::UserTable>& StandaloneWtUiModel::userTables() const { return proc.getUserTables(); }
const std::vector<std::shared_ptr<const fable::GeneratedTable>>& StandaloneWtUiModel::factoryTables() const { return proc.factoryTables(); }
int StandaloneWtUiModel::maxUserTables() const { return proc.maxUserTables(); }
int StandaloneWtUiModel::addUserTable(fable::UserTable v) { return proc.addUserTable(std::move(v)); }
void StandaloneWtUiModel::deleteUserTable(int i) { proc.deleteUserTable(i); }
void StandaloneWtUiModel::renameUserTable(int i, std::string n) { proc.renameUserTable(i, std::move(n)); }
void StandaloneWtUiModel::updateUserTable(int i, fable::UserTable v) { proc.updateUserTable(i, std::move(v)); }
int StandaloneWtUiModel::duplicateUserTable(int i) { return proc.duplicateUserTable(i); }
int StandaloneWtUiModel::duplicateFactoryTable(int i) { return proc.duplicateFactoryTable(i); }

void FableAudioProcessor::getStateInformation(juce::MemoryBlock& destData) {
    auto state = apvts.copyState();
    if (!state.isValid()) return;
    // Wrap the parameter tree plus the user-table pool so both round-trip with
    // the host project. Each table stores its raw single-cycle frames (base64
    // little-endian float); the band-limited pyramid is rebuilt on load.
    juce::ValueTree root("FABLESTATE");
    root.setProperty("schemaVersion", 1, nullptr);
    root.appendChild(state, nullptr);
    juce::ValueTree pool("USERTABLES");
    for (const auto& u : userTables) {
        juce::ValueTree t("TABLE");
        t.setProperty("name", juce::String(u.name), nullptr);
        t.setProperty("frames", u.frames, nullptr);
        t.setProperty("wave", juce::Base64::toBase64(u.wave.data(),
                       u.wave.size() * sizeof(float)), nullptr);
        pool.appendChild(t, nullptr);
    }
    root.appendChild(pool, nullptr);

    // Note sequencer session: all 4 patterns in the web's packed 3-byte/step
    // layout (base64) + the chain + the edit pattern (BL-1 BASS-child scheme).
    juce::ValueTree seq("NOTESEQ");
    seq.setProperty("automation",juce::JSON::toString(automationToVar(automation_),false,17),nullptr);
    seq.setProperty("arp", juce::JSON::toString(arpToVar(arpSettings_), false, 17), nullptr);
    seq.setProperty("seqOn", isSeqEnabled(), nullptr);
    seq.setProperty("patterns",
        juce::Base64::toBase64(patterns_.data(), patterns_.size()), nullptr);
    juce::StringArray chainStr;
    for (int c : chain_) chainStr.add(juce::String(c));
    seq.setProperty("chain", chainStr.joinIntoString(","), nullptr);
    seq.setProperty("editPattern", editPattern_, nullptr);
    seq.setProperty("sequenceRhythm", juce::JSON::toString(fable::sequenceRhythmToVar(seqRhythm_), true), nullptr);
    root.appendChild(seq, nullptr);

    if (auto xml = root.createXml()) copyXmlToBinary(*xml, destData);
}

void FableAudioProcessor::setStateInformation(const void* data, int sizeInBytes) {
    agentStateGeneration_.fetch_add(1);
    auto xml = getXmlFromBinary(data, sizeInBytes);
    if (!xml) return;
    fui::ProgramDirtyTracker::LoadScope loading(programDirty_);

    juce::ValueTree params, pool, seq;
    if (xml->hasTagName("FABLESTATE")) {
        auto root = juce::ValueTree::fromXml(*xml);
        params = root.getChildWithName(apvts.state.getType());
        pool   = root.getChildWithName("USERTABLES");
        seq    = root.getChildWithName("NOTESEQ");
    } else if (xml->hasTagName(apvts.state.getType())) {
        params = juce::ValueTree::fromXml(*xml); // legacy: bare parameter tree
    }

    ArpSettings restoredArp;
    arpFromVar(juce::JSON::parse(seq.getProperty("arp").toString()), restoredArp);
    setArpSettings(restoredArp);
    setSeqEnabled((bool)seq.getProperty("seqOn", true));
    // Restore the sequencer session. Always reset to defaults first so a
    // legacy bare-PARAMS state (no NOTESEQ child) never inherits stale
    // patterns or chain from a previously loaded preset/project.
    patterns_ = fable::makeEmptySeqPatterns();
    chain_ = { 0 };
    editPattern_ = 0;
    if (seq.isValid()) {
        juce::MemoryOutputStream raw;
        if (juce::Base64::convertFromBase64(raw, seq.getProperty("patterns", "").toString())
            && raw.getDataSize() == patterns_.size())
            std::memcpy(patterns_.data(), raw.getData(), patterns_.size());
        juce::StringArray chainStr;
        chainStr.addTokens(seq.getProperty("chain", "").toString(), ",", "");
        std::vector<int> c;
        for (const auto& s : chainStr)
            if (s.trim().isNotEmpty())
                c.push_back(juce::jlimit(0, fable::SEQ_NPATTERNS - 1, s.getIntValue()));
        setChain(c);
        editPattern_ = juce::jlimit(0, fable::SEQ_NPATTERNS - 1,
                                    (int)seq.getProperty("editPattern", 0));
    }
    std::vector<AutoLane> restoredAutomation;
    if (seq.isValid())
        automationFromVar(juce::JSON::parse(seq.getProperty("automation").toString()), restoredAutomation, Machine::WT1);
    automationHistory_.clear(); setSequenceAutomation(restoredAutomation, false);
    {   // melodic POLY (absent in older states = off)
        fable::SequenceRhythm restoredRhythm;
        if (seq.isValid() && seq.hasProperty("sequenceRhythm"))
            fable::sequenceRhythmFromVar(juce::JSON::parse(seq.getProperty("sequenceRhythm").toString()), restoredRhythm);
        setSequenceRhythm(restoredRhythm, false);
    }
    shareSeqState(true, true);
    pushCmd(CmdPanic);

    // Restore user tables first so the engine has them before params apply.
    userTables.clear();
    if (pool.isValid()) {
        for (int i = 0; i < pool.getNumChildren() && (int)userTables.size() < fable::MAX_USER_TABLES; ++i) {
            auto t = pool.getChild(i);
            juce::String name = t.getProperty("name", "USER");
            int frames = (int)t.getProperty("frames", 1);
            juce::MemoryOutputStream raw;
            if (juce::Base64::convertFromBase64(raw, t.getProperty("wave", "").toString())) {
                // Don't trust the persisted size: cap the decoded float count to
                // what a valid table can hold so corrupt/hostile state can't
                // trigger a huge allocation. userTableFromWave clamps frames too.
                size_t maxFloats = (size_t)fable::MAX_FRAMES * fable::SIZE;
                int n = (int)std::min((size_t)(raw.getDataSize() / sizeof(float)), maxFloats);
                if (n > 0) {
                    std::vector<float> wave((size_t)n);
                    std::memcpy(wave.data(), raw.getData(), (size_t)n * sizeof(float));
                    userTables.push_back(fable::userTableFromWave(name.toStdString(), frames, wave));
                }
            }
        }
    }
    rebuildEngineTables();

    if (params.isValid()) {
        const auto& info = paramInfo();
        auto sanitizeValue = [](const ParamInfo& d, const juce::var& raw) -> float {
            const juce::String s = raw.toString().trim();
            if (s.isEmpty() || s.containsIgnoreCase("nan") || s.containsIgnoreCase("inf"))
                return d.def;
            double v = (double)raw;
            if (!std::isfinite(v)) return d.def;
            if (d.kind == Kind::Bool) return v != 0.0 ? 1.0f : 0.0f;
            if (d.kind == Kind::Enum) {
                const double hi = d.options ? (double)(d.options->size() - 1) : (double)d.max;
                return (float)std::clamp(std::round(v), 0.0, hi);
            }
            v = std::clamp(v, (double)d.min, (double)d.max);
            if (d.curve == Curve::Int) v = std::round(v);
            return (float)v;
        };
        for (int i = 0; i < params.getNumChildren(); ++i) {
            auto child = params.getChild(i);
            const juce::String pid = child.getProperty("id").toString();
            const int idx = idFromString(pid.toStdString());
            if (idx >= 0 && idx < NUM_PARAMS && child.hasProperty("value")) {
                const float clean = sanitizeValue(info[(size_t)idx], child.getProperty("value"));
                child.setProperty("value", clean, nullptr);
            }
        }
        apvts.replaceState(params);
        // Defensive post-restore clamp in case any parameter remained non-finite or out of range.
        for (size_t i = 0; i < (size_t)NUM_PARAMS; ++i) {
            if (!rawParams[i]) continue;
            const auto& d = info[i];
            const float cur = rawParams[i]->load(std::memory_order_relaxed);
            const float lo = (d.kind == Kind::Bool || d.kind == Kind::Enum) ? 0.0f : d.min;
            const float hi = d.kind == Kind::Bool ? 1.0f
                           : (d.kind == Kind::Enum && d.options) ? (float)(d.options->size() - 1)
                           : d.max;
            if (!std::isfinite(cur) || cur < lo || cur > hi) {
                const float clean = std::isfinite(cur) ? std::clamp(cur, lo, hi) : d.def;
                if (auto* param = apvts.getParameter(d.pid)) {
                    const float norm = (d.kind == Kind::Bool) ? (clean != 0.0f ? 1.0f : 0.0f)
                                     : (d.kind == Kind::Enum) ? param->convertTo0to1(clean)
                                     : valueToNorm(d, clean);
                    param->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, norm));
                }
            }
        }
    }
}

juce::AudioProcessorEditor* FableAudioProcessor::createEditor() {
    return new FableAudioProcessorEditor(*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() {
    return new FableAudioProcessor();
}
