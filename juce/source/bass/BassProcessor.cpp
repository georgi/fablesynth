#include "../seq/SequenceRhythmCodec.h"
#include "BassProcessor.h"
#include "BassEditor.h"
#include "../ui/ArpCodec.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>

using namespace fable;

fable::FableAgent& BassAudioProcessor::getAgent() {
    if (!agent_) {
        const auto& info = bassParamInfo();
        juce::StringArray presetNames;
        for (const auto& patch : bassFactoryPatches()) presetNames.add(juce::String(patch.name));
        agent_ = fable::makeApvtsAgent(*this, apvts, info.data(), info.size(), agentStateGeneration_, [this, presetNames](codeact::Snapshot& snapshot) {
            snapshot.audio = fable::agentAudioMeasurements(agentOutputMeter_.snapshot(), "Final main output after device FX/output processing");
            juce::Array<codeact::Json> effects;
            effects.add(fable::agentFxMeters(fxTelemetry(), "instrument"));
            snapshot.meters = fable::agentMeterObservations(snapshot.audio, effects);
            snapshot.references = fable::agentPresetReferences("BL-1", presetNames, getCurrentProgram());
        });
    }
    return *agent_;
}


// ---- construction --------------------------------------------------------

BassAudioProcessor::BassAudioProcessor()
    : juce::AudioProcessor(BusesProperties()
          .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      apvts(*this, nullptr, "PARAMS", createLayout()) {
    // Cache raw atomic pointers, indexed by the engine's flat parameter id.
    const auto& info = bassParamInfo();
    for (int i = 0; i < BL_NUM_PARAMS; ++i)
        rawParams_[(size_t)i] = apvts.getRawParameterValue(info[(size_t)i].pid);

    // The BL-1 table list: the 6 WT-1 procedurals, web order (TABLE_NAMES).
    // One process-wide build, shared by every instance (finding J5).
    tables_ = sharedFactoryTables();
    engine.setTables(tables_);

    // Boot on ACID LINE like the web app (params + patterns + chain).
    setCurrentProgram(0);
    for (auto& s : scopeBuf_) s.store(0.0f, std::memory_order_relaxed);
    if (juce::MessageManager::getInstanceWithoutCreating() != nullptr)
        tableDrainTimer_.startTimer(500);
}

BassAudioProcessor::~BassAudioProcessor() {
    tableDrainTimer_.stopTimer();
    engine.collectRetiredTables();
}

// Build the APVTS layout from the canonical descriptor table, using the exact
// same value<->norm mapping as the web app so curves are identical. Grouped
// SOUND / SEQ / FX so hosts display a sane 52-parameter tree.
juce::AudioProcessorValueTreeState::ParameterLayout BassAudioProcessor::createLayout() {
    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    const auto& info = bassParamInfo();

    auto make = [](const ParamInfo& d) -> std::unique_ptr<juce::RangedAudioParameter> {
        const int version = d.id >= BL_FXCOMP_ATT ? 4 : d.id >= BL_FXEQ_ON ? 3 : d.id >= BL_FXCOMP_ON ? 2 : 1;
        juce::ParameterID pid(d.pid, version);
        // Host-facing name derived from the id so it stays unique (the short
        // labels repeat: LVL, MIX, ...) — WT-1/DR-1 scheme.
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

    auto sound = std::make_unique<juce::AudioProcessorParameterGroup>("sound", "SOUND", " | ");
    for (int i = 0; i < BL_FXDRIVE_ON; ++i)
        sound->addChild(make(info[(size_t)i]));
    layout.add(std::move(sound));
    auto fxg = std::make_unique<juce::AudioProcessorParameterGroup>("fx", "FX", " | ");
    for (int i = BL_FXDRIVE_ON; i < BL_SEQ_BPM; ++i)
        fxg->addChild(make(info[(size_t)i]));
    layout.add(std::move(fxg));
    auto seq = std::make_unique<juce::AudioProcessorParameterGroup>("seq", "SEQ", " | ");
    for (int i = BL_SEQ_BPM; i < BL_NUM_PARAMS; ++i)
        seq->addChild(make(info[(size_t)i]));
    layout.add(std::move(seq));
    return layout;
}

void BassAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock) {
    agentOutputMeter_.prepare(sampleRate, getMainBusNumOutputChannels());
    engine.prepare(sampleRate);
    arpInput_.clear(); arpInput_.set(arpSettings_); applyArp();
    // Message thread: reclaim any table set retired by an earlier publish
    // (Finding J3) before publishing this one.
    engine.setTables(tables_);
    fx.prepare(sampleRate);
    // Finding J1: start the FX coefficient ramps at the current patch values
    // rather than gliding up from the prepare defaults on the first block.
    fx.setParams(engine.params());
    fx.snapRamps();
    lastFxParams_ = engine.params();
    fxParamsPrimed_ = true;
    const int lat = fx.latencySamples();
    setLatencySamples(lat);
    bypassDelayL_.prepare(std::max(1, lat + 4));
    bypassDelayR_.prepare(std::max(1, lat + 4));
    bypassState_ = BypassState::Uninitialized;
    bypassWet_ = 1.0f;
    bypassFadeStep_ = 1.0f / (float)std::max(1, (int)std::lround(0.007 * sampleRate));
    // Sized generously here (stereo) so processBlock and processBlockBypassed
    // never allocate; oversized host blocks are rendered in chunks of this capacity.
    scratch_.setSize(2, std::max(samplesPerBlock, 8192));
    currentSr_.store(sampleRate, std::memory_order_relaxed);
    // Re-sync sequencer content into the (possibly reset) engine.
    shareSeqState(true, true, true);
}

void BassAudioProcessor::reset() {
    engine.reset();
    fx.reset();
    bypassDelayL_.reset();
    bypassDelayR_.reset();
    bypassState_ = BypassState::Uninitialized;
    bypassWet_ = 1.0f;
    agentOutputMeter_.reset();
    for (auto& s : scopeBuf_) s.store(0.0f, std::memory_order_relaxed);
    scopeW_.store(0, std::memory_order_release);
}

bool BassAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const {
    auto s = layouts.getChannelSet(false, 0);
    return s == juce::AudioChannelSet::stereo() || s == juce::AudioChannelSet::mono();
}

// ---- tables ---------------------------------------------------------------

const fable::GeneratedTable* BassAudioProcessor::tableAt(int idx) const {
    if (idx < 0 || idx >= (int)tables_.size()) return nullptr;
    return tables_[(size_t)idx].get();
}

// ---- audition / transport (message thread) --------------------------------

void BassAudioProcessor::pushCmd(int type, int a, float v) {
    int s1, sz1, s2, sz2;
    cmdFifo_.prepareToWrite(1, s1, sz1, s2, sz2);
    if (sz1 > 0)      cmds_[(size_t)s1] = { type, a, v };
    else if (sz2 > 0) cmds_[(size_t)s2] = { type, a, v };
    cmdFifo_.finishedWrite(sz1 + sz2);
}

void BassAudioProcessor::noteOn(int semi, float vel) {
    pushCmd(CmdNoteOn, semi, juce::jlimit(0.0f, 1.0f, vel));
}

void BassAudioProcessor::noteOff(int semi) {
    pushCmd(CmdNoteOff, semi, 0);
}

void BassAudioProcessor::setSeqPlaying(bool on) {
    pushCmd(on ? CmdPlay : CmdStop, 0, 0);
    seqPlaying_.store(on); // optimistic; processBlock republishes the engine's state
}

// ---- patterns / chain (message thread) -------------------------------------

// Publish a complete sequencer snapshot into the lock-free triple buffer;
// newer edits coalesce cleanly without locking or allocating on the audio thread.
void BassAudioProcessor::shareSeqState(bool patterns, bool chain, bool rhythm) {
    if (patterns) ++patternsRev_;
    if (chain)    ++chainRev_;
    if (rhythm)   ++rhythmRev_;
    auto& snapshot = seqSnapshots_[seqWrite_];
    snapshot.patterns = patterns_;
    snapshot.chainSize = juce::jlimit(1, BL_NPATTERNS, (int)chain_.size());
    for (int i = 0; i < snapshot.chainSize; ++i)
        snapshot.chain[(size_t)i] = juce::jlimit(0, BL_NPATTERNS - 1, chain_[(size_t)i]);
    snapshot.rhythm = seqRhythm_;
    snapshot.patternsRev = patternsRev_;
    snapshot.chainRev = chainRev_;
    snapshot.rhythmRev = rhythmRev_;
    seqWrite_ = seqMiddle_.exchange(seqWrite_ | kSeqDirty, std::memory_order_acq_rel) & ~kSeqDirty;
}

fable::BassSeqStep BassAudioProcessor::getSeqStep(int pattern, int step) const {
    if (pattern < 0 || pattern >= BL_NPATTERNS || step < 0 || step >= BL_STEPS)
        return {};
    return getBassStep(patterns_.data(), pattern, step);
}

void BassAudioProcessor::setSeqStep(int pattern, int step, const fable::BassSeqStep& s) {
    if (pattern < 0 || pattern >= BL_NPATTERNS || step < 0 || step >= BL_STEPS)
        return;
    setBassStep(patterns_.data(), pattern, step, s);
    programDirty_.markEdited();
    shareSeqState(true, false);
}

std::vector<uint8_t> BassAudioProcessor::getPatternBytes() const {
    return std::vector<uint8_t>(patterns_.begin(), patterns_.end());
}

void BassAudioProcessor::setPatternBytes(const std::vector<uint8_t>& bytes) {
    std::copy_n(bytes.begin(), std::min(bytes.size(), patterns_.size()), patterns_.begin());
    programDirty_.markEdited();
    shareSeqState(true, false);
}

void BassAudioProcessor::setChain(std::vector<int> c) {
    const int bars = juce::jlimit(1, BL_NPATTERNS, (int)c.size());
    chain_.resize((size_t)bars);
    std::iota(chain_.begin(), chain_.end(), 0);
    programDirty_.markEdited();
    shareSeqState(false, true);
}

void BassAudioProcessor::setSequenceRhythm(const fable::SequenceRhythm& r) {
    if (!fable::validSequenceRhythm(r)) return;
    programDirty_.markEdited();
    publishSequenceRhythm(r);
}

void BassAudioProcessor::publishSequenceRhythm(const fable::SequenceRhythm& r) {
    seqRhythm_ = r;
    shareSeqState(false, false, true);
}

void BassAudioProcessor::setEditPattern(int p) {
    editPattern_ = juce::jlimit(0, BL_NPATTERNS - 1, p);
}

// ---- patches as programs ----------------------------------------------------

void BassAudioProcessor::setCurrentProgram(int index) {
    agentStateGeneration_.fetch_add(1);
    const auto& bank = bassFactoryPatches();
    if (index < 0 || index >= (int)bank.size()) return;
    currentProgram_ = index;
    fui::ProgramDirtyTracker::LoadScope loading(programDirty_);
    const BassPatch& patch = bank[(size_t)index];

    // Apply patch values onto the APVTS so the host + UI reflect them.
    BassParamArray pv = applyBassPatch(patch);
    const auto& info = bassParamInfo();
    for (int i = 0; i < BL_NUM_PARAMS; ++i) {
        if (auto* param = apvts.getParameter(info[(size_t)i].pid)) {
            const auto& d = info[(size_t)i];
            float norm = (d.kind == Kind::Bool) ? (pv[(size_t)i] != 0.0f ? 1.0f : 0.0f)
                       : (d.kind == Kind::Enum) ? param->convertTo0to1(pv[(size_t)i])
                       : valueToNorm(d, pv[(size_t)i]);
            param->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, norm));
        }
    }

    // Non-param patch content: patterns + chain (patchToState).
    if ((int)patch.patterns.size() == BL_PATTERN_BYTES)
        std::copy(patch.patterns.begin(), patch.patterns.end(), patterns_.begin());
    const int bars = juce::jlimit(1, BL_NPATTERNS, (int)patch.chain.size());
    chain_.resize((size_t)bars);
    std::iota(chain_.begin(), chain_.end(), 0);
    for (int& c : chain_) c = juce::jlimit(0, BL_NPATTERNS - 1, c);
    editPattern_ = chain_[0];
    pushCmd(CmdPanic, 0, 0);          // web loadPatchByValue panics the voice
    pushCmd(CmdSnapParams, 0, 0);     // Finding J1: a patch load is not an automation move
    shareSeqState(true, true);
    publishSequenceRhythm({});        // factory patches carry no POLY (web patchToState default)
}

std::vector<float> BassAudioProcessor::captureParamValues() {
    return fui::readAllParams(apvts, bassParamInfo());
}

void BassAudioProcessor::restoreSound(int program, const std::vector<float>& values, const std::vector<uint8_t>& patterns,
                                      int chainBars, int editPattern, bool dirty) {
    agentStateGeneration_.fetch_add(1);
    if (program >= 0 && program < (int)bassFactoryPatches().size()) currentProgram_ = program;
    {
        fui::ProgramDirtyTracker::LoadScope loading(programDirty_);
        fui::writeAllParams(apvts, bassParamInfo(), values);
        if ((int)patterns.size() == BL_PATTERN_BYTES) std::copy(patterns.begin(), patterns.end(), patterns_.begin());
        chain_.resize((size_t)juce::jlimit(1, BL_NPATTERNS, chainBars));
        std::iota(chain_.begin(), chain_.end(), 0);
        editPattern_ = juce::jlimit(0, BL_NPATTERNS - 1, editPattern);
        pushCmd(CmdPanic, 0, 0);
        pushCmd(CmdSnapParams, 0, 0);
        shareSeqState(true, true);
    }
    programDirty_.setDirty(dirty);
}

const juce::String BassAudioProcessor::getProgramName(int index) {
    const auto& bank = bassFactoryPatches();
    if (index < 0 || index >= (int)bank.size()) return {};
    return juce::String(bank[(size_t)index].name);
}

// ---- audio ------------------------------------------------------------------

void BassAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) {
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    const int numCh = buffer.getNumChannels();
    if (n <= 0 || numCh <= 0) return;
    for (int ch = 2; ch < numCh; ++ch)
        buffer.clear(ch, 0, n);
    const int cap = scratch_.getNumSamples();
    if (cap <= 0 || scratch_.getNumChannels() < 2) {
        buffer.clear();
        return;
    }

    if (bypassState_ == BypassState::Uninitialized) {
        bypassState_ = BypassState::Active;
        bypassWet_ = 1.0f;
    } else {
        bypassState_ = BypassState::Active;
    }

    // Pull current parameter values into the engine's flat array.
    auto& p = engine.params();
    for (int i = 0; i < BL_NUM_PARAMS; ++i)
        if (rawParams_[(size_t)i]) p[(size_t)i] = rawParams_[(size_t)i]->load(std::memory_order_relaxed);
    if (!fxParamsPrimed_ || std::memcmp(p.data(), lastFxParams_.data(), sizeof(p)) != 0) {
        fx.setParams(p);
        lastFxParams_ = p;
        fxParamsPrimed_ = true;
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
    engine.setSeqEnabled(seqEnabled_.load(std::memory_order_relaxed));
    engine.setHostTransport(ppq, synced ? bpm : 120.0,
                            hostRolling && hasPpq && synced);
    hostSynced_.store(synced, std::memory_order_relaxed);
    hostPlaying_.store(hostRolling, std::memory_order_relaxed);
    hostBpm_.store(synced ? bpm : 0.0, std::memory_order_relaxed);

    ArpSettings arpUpdate;
    if (arpMailbox_.consume(arpUpdate, arpVersion_)) {
        if (arpUpdate.enabled != arpInput_.settings.enabled || arpUpdate.keys != arpInput_.settings.keys) engine.panic();
        arpInput_.set(arpUpdate); applyArp();
    }
    // Drain the UI command FIFO (audition/transport).
    {
        int s1, sz1, s2, sz2;
        cmdFifo_.prepareToRead(cmdFifo_.getNumReady(), s1, sz1, s2, sz2);
        auto run = [&](int start, int count) {
            for (int i = 0; i < count; ++i) {
                const Cmd& c = cmds_[(size_t)(start + i)];
                switch (c.type) {
                    case CmdNoteOn:
                        if (arpInput_.key(c.a + BL_ROOT_MIDI, true)) applyArp();
                        else engine.keyOn(c.a, c.v);
                        break;
                    case CmdNoteOff:
                        if (arpInput_.key(c.a + BL_ROOT_MIDI, false)) applyArp();
                        else engine.keyOff(c.a);
                        break;
                    case CmdPlay:    engine.play();           break;
                    case CmdStop:    engine.stop();           break;
                    case CmdPanic:   engine.panic(); arpInput_.clear(); applyArp(); break;
                    case CmdArpClear: arpInput_.clear(); applyArp(); break;
                    // Finding J1: a patch or session load replaces every value at
                    // once — jump the smoothers to it instead of gliding 45
                    // parameters over 12 ms.
                    case CmdSnapParams: engine.snapParams();  break;
                }
            }
        };
        run(s1, sz1); run(s2, sz2);
        cmdFifo_.finishedRead(sz1 + sz2);
    }

    // Acquire the newest complete pattern/chain/rhythm edit lock-free.
    if (seqMiddle_.load(std::memory_order_acquire) & kSeqDirty) {
        seqRead_ = seqMiddle_.exchange(seqRead_, std::memory_order_acq_rel) & ~kSeqDirty;
        const auto& snapshot = seqSnapshots_[seqRead_];
        if (snapshot.patternsRev != appliedPatternsRev_) {
            engine.setPatterns(snapshot.patterns.data(), (int)snapshot.patterns.size());
            appliedPatternsRev_ = snapshot.patternsRev;
        }
        if (snapshot.chainRev != appliedChainRev_) {
            engine.setChain(snapshot.chain.data(), snapshot.chainSize);
            appliedChainRev_ = snapshot.chainRev;
            applyArp(); // a chord track spans the sequence length
        }
        if (snapshot.rhythmRev != appliedRhythmRev_) {
            engine.setSequenceRhythm(snapshot.rhythm);
            appliedRhythmRev_ = snapshot.rhythmRev;
        }
    }

    // Sample-accurate MIDI: render engine+FX up to each event's offset, apply
    // the event, continue (FX state is continuous across segments). Notes
    // audition the mono voice around root C2 (36) through the same
    // last-note/legato path as the on-screen keyboard. The engine ignores them
    // while the sequencer is playing (it owns the voice). Segments are capped
    // at the scratch capacity so oversized host blocks never allocate here.
    const bool isStereo = numCh > 1;
    float* L = buffer.getWritePointer(0);
    float* R = isStereo ? buffer.getWritePointer(1) : scratch_.getWritePointer(0);
    const int lat = getLatencySamples();
    int pos = 0;
    auto renderTo = [&](int end) {
        while (pos < end) {
            const int len = std::min(end - pos, cap);
            float* l = L + pos;
            float* r = isStereo ? R + pos : R; // mono host: scratch reused per chunk
            if (bypassWet_ < 1.0f) {
                float* wL = scratch_.getWritePointer(0);
                float* wR = scratch_.getWritePointer(1);
                engine.render(wL, wR, len);
                fx.process(wL, wR, len);
                for (int i = 0; i < len; ++i) {
                    const float inL = l[i];
                    const float inR = isStereo ? r[i] : inL;
                    bypassDelayL_.write(inL);
                    bypassDelayR_.write(inR);
                    const float dryL = lat > 0 ? bypassDelayL_.read((double)(lat + 1)) : inL;
                    const float dryR = lat > 0 ? bypassDelayR_.read((double)(lat + 1)) : inR;
                    bypassWet_ = std::min(1.0f, bypassWet_ + bypassFadeStep_);
                    const float outL = dryL * (1.0f - bypassWet_) + wL[i] * bypassWet_;
                    const float outR = dryR * (1.0f - bypassWet_) + wR[i] * bypassWet_;
                    if (isStereo) { l[i] = outL; r[i] = outR; }
                    else          { l[i] = 0.5f * (outL + outR); }
                }
            } else {
                engine.render(l, r, len);
                fx.process(l, r, len);
                if (!isStereo) // mono host: downmix
                    for (int i = 0; i < len; ++i) l[i] = 0.5f * (l[i] + r[i]);
            }
            pos += len;
        }
    };
    for (const auto meta : midi) {
        renderTo(juce::jlimit(0, n, meta.samplePosition));
        const auto m = meta.getMessage();
        if (m.isNoteOn()) {
            // Finding B8: hard MIDI velocity drives the accent path (louder +
            // brighter, shorter filter env), the 303-clone mapping; softer
            // notes stay on plain level. The UI keyboard keeps the plain path.
            const float mv = m.getFloatVelocity();
            if (arpInput_.key(m.getNoteNumber(), true)) applyArp();
            else engine.keyOn(m.getNoteNumber() - BL_ROOT_MIDI, mv, mv >= BL_MIDI_ACCENT_VEL);
            midiGlow_.store(20, std::memory_order_relaxed);
        } else if (m.isNoteOff()) {
            if (arpInput_.key(m.getNoteNumber(), false)) applyArp();
            else engine.keyOff(m.getNoteNumber() - BL_ROOT_MIDI);
        } else if (m.isAllSoundOff()) {
            // CC 120: immediate silence (kill voice + clear FX tails).
            engine.panic();
            fx.reset();
            arpInput_.clear();
            applyArp();
        } else if (m.isAllNotesOff()) {
            // CC 123: cleanly release all held/sustained notes.
            engine.allNotesOff();
            arpInput_.clear();
            applyArp();
        } else if (m.isPitchWheel()) {
            engine.setPitchBend(((double)m.getPitchWheelValue() - 8192.0) / 8192.0 * 2.0);
            midiGlow_.store(20, std::memory_order_relaxed);
        } else if (m.isController()) {
            const int cc = m.getControllerNumber();
            const int val = m.getControllerValue();
            if (cc == 64) {
                engine.setSustainPedal(val >= 64);
            } else if (cc == 1) {
                engine.setModWheel((double)val / 127.0);
                midiGlow_.store(20, std::memory_order_relaxed);
            }
        } else if (m.isChannelPressure()) {
            engine.setChannelPressure((double)m.getChannelPressureValue() / 127.0);
            midiGlow_.store(20, std::memory_order_relaxed);
        }
    }
    renderTo(n);

    // Publish transport/viz feedback for the editor.
    curStep_.store(engine.currentStep(), std::memory_order_relaxed);
    curPattern_.store(engine.currentPattern(), std::memory_order_relaxed);
    seqPlaying_.store(engine.isPlaying(), std::memory_order_relaxed);
    curSemi_.store(engine.vizSemi, std::memory_order_relaxed);
    vizPos_.store(engine.vizPos, std::memory_order_relaxed);
    vizEnv_.store(engine.vizEnv, std::memory_order_relaxed);
    vizFenv_.store(engine.vizFenv, std::memory_order_relaxed);
    vizCut_.store(engine.vizCut, std::memory_order_relaxed);
    vizGate_.store(engine.vizGate, std::memory_order_relaxed);
    if (int g = midiGlow_.load(std::memory_order_relaxed); g > 0)
        midiGlow_.store(g - 1, std::memory_order_relaxed);

    // Post-FX scope ring buffer (mono mix) with release/acquire publication.
    {
        const float* l0 = buffer.getReadPointer(0);
        const float* r0 = isStereo ? buffer.getReadPointer(1) : l0;
        int w = scopeW_.load(std::memory_order_relaxed);
        for (int i = 0; i < n; ++i)
            scopeBuf_[(size_t)((w + i) & (kScopeSize - 1))].store(0.5f * (l0[i] + r0[i]), std::memory_order_relaxed);
        scopeW_.store(w + n, std::memory_order_release);
        outputTap_->write(l0, r0, n);
    }
    // Fixed-window measurement of the actual final output. No allocation or locking.
    const float* meterChannels[2] { buffer.getReadPointer(0),
        isStereo ? buffer.getReadPointer(1) : nullptr };
    agentOutputMeter_.process(meterChannels, std::min(2, numCh), n);
}

void BassAudioProcessor::processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& /*midi*/) {
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    const int numCh = buffer.getNumChannels();
    if (n <= 0 || numCh <= 0) return;
    for (int ch = 2; ch < numCh; ++ch)
        buffer.clear(ch, 0, n);
    const int cap = scratch_.getNumSamples();
    if (cap <= 0 || scratch_.getNumChannels() < 2) {
        buffer.clear();
        return;
    }

    if (bypassState_ == BypassState::Uninitialized) {
        bypassState_ = BypassState::Bypassed;
        bypassWet_ = 0.0f;
    } else if (bypassState_ == BypassState::Active) {
        bypassState_ = BypassState::Bypassed;
        engine.allNotesOff();
    }

    const bool isStereo = numCh > 1;
    float* L = buffer.getWritePointer(0);
    float* R = isStereo ? buffer.getWritePointer(1) : nullptr;
    const int lat = getLatencySamples();

    int pos = 0;
    while (pos < n) {
        const int len = std::min(n - pos, cap);
        if (bypassWet_ > 0.0f) {
            float* wL = scratch_.getWritePointer(0);
            float* wR = scratch_.getWritePointer(1);
            engine.render(wL, wR, len);
            fx.process(wL, wR, len);
            for (int i = 0; i < len; ++i) {
                const float inL = L[pos + i];
                const float inR = isStereo ? R[pos + i] : inL;
                bypassDelayL_.write(inL);
                bypassDelayR_.write(inR);
                const float dryL = lat > 0 ? bypassDelayL_.read((double)(lat + 1)) : inL;
                const float dryR = lat > 0 ? bypassDelayR_.read((double)(lat + 1)) : inR;
                bypassWet_ = std::max(0.0f, bypassWet_ - bypassFadeStep_);
                const float outL = dryL * (1.0f - bypassWet_) + wL[i] * bypassWet_;
                const float outR = dryR * (1.0f - bypassWet_) + wR[i] * bypassWet_;
                if (isStereo) { L[pos + i] = outL; R[pos + i] = outR; }
                else          { L[pos + i] = 0.5f * (outL + outR); }
            }
        } else {
            for (int i = 0; i < len; ++i) {
                const float inL = L[pos + i];
                const float inR = isStereo ? R[pos + i] : inL;
                bypassDelayL_.write(inL);
                bypassDelayR_.write(inR);
                const float dryL = lat > 0 ? bypassDelayL_.read((double)(lat + 1)) : inL;
                const float dryR = lat > 0 ? bypassDelayR_.read((double)(lat + 1)) : inR;
                if (isStereo) { L[pos + i] = dryL; R[pos + i] = dryR; }
                else          { L[pos + i] = 0.5f * (dryL + dryR); }
            }
        }
        pos += len;
    }

    {
        const float* l0 = buffer.getReadPointer(0);
        const float* r0 = isStereo ? buffer.getReadPointer(1) : l0;
        int w = scopeW_.load(std::memory_order_relaxed);
        for (int i = 0; i < n; ++i)
            scopeBuf_[(size_t)((w + i) & (kScopeSize - 1))].store(0.5f * (l0[i] + r0[i]), std::memory_order_relaxed);
        scopeW_.store(w + n, std::memory_order_release);
        outputTap_->write(l0, r0, n);
    }
}

void BassAudioProcessor::readScope(float* dst, int n) const {
    if (!dst || n <= 0) return;
    const int w = scopeW_.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        dst[i] = scopeBuf_[(size_t)((w - n + i) & (kScopeSize - 1))].load(std::memory_order_relaxed);
}

// ---- state ------------------------------------------------------------------

static void sanitizeApvtsTree(juce::ValueTree& params) {
    const auto& info = bassParamInfo();
    for (int i = 0; i < params.getNumChildren(); ++i) {
        auto child = params.getChild(i);
        const int id = bassIdFromString(child.getProperty("id").toString().toStdString());
        if (id < 0 || id >= BL_NUM_PARAMS) continue;
        const auto& d = info[(size_t)id];
        double v = d.def;
        const auto prop = child.getProperty("value");
        if (prop.isDouble() || prop.isInt() || prop.isInt64() || prop.isBool()) {
            v = (double)prop;
        } else {
            const auto s = prop.toString().trim();
            if (s.isNotEmpty()) {
                try { v = std::stod(s.toStdString()); }
                catch (...) { v = d.def; }
            }
        }
        if (!std::isfinite(v)) v = d.def;
        else v = std::clamp(v, (double)d.min, (double)d.max);
        if (d.kind == Kind::Bool) v = v > 0.5 ? 1.0 : 0.0;
        else if (d.kind == Kind::Enum || d.curve == Curve::Int) v = std::clamp(std::round(v), (double)d.min, (double)d.max);
        child.setProperty("value", (float)v, nullptr);
    }
}

void BassAudioProcessor::getStateInformation(juce::MemoryBlock& destData) {
    auto state = apvts.copyState();
    if (!state.isValid()) return;
    // DR-1 scheme: parameter tree + a BASS child carrying the non-param
    // session (patterns/chain/edit pattern).
    juce::ValueTree root("BL1STATE");
    root.setProperty("schemaVersion", 1, nullptr);
    root.appendChild(state, nullptr);

    juce::ValueTree bass("BASS");
    bass.setProperty("arp", juce::JSON::toString(arpToVar(arpSettings_), false, 17), nullptr);
    bass.setProperty("seqOn", isSeqEnabled(), nullptr);
    bass.setProperty("patterns",
        juce::Base64::toBase64(patterns_.data(), patterns_.size()), nullptr);
    juce::StringArray chainStr;
    for (int c : chain_) chainStr.add(juce::String(c));
    bass.setProperty("chain", chainStr.joinIntoString(","), nullptr);
    bass.setProperty("editPattern", editPattern_, nullptr);
    bass.setProperty("sequenceRhythm", juce::JSON::toString(fable::sequenceRhythmToVar(seqRhythm_), true), nullptr);
    root.appendChild(bass, nullptr);

    if (auto xml = root.createXml()) copyXmlToBinary(*xml, destData);
}

void BassAudioProcessor::setStateInformation(const void* data, int sizeInBytes) {
    agentStateGeneration_.fetch_add(1);
    auto xml = getXmlFromBinary(data, sizeInBytes);
    if (!xml) return;
    fui::ProgramDirtyTracker::LoadScope loading(programDirty_);

    juce::ValueTree params, bass;
    if (xml->hasTagName("BL1STATE")) {
        auto root = juce::ValueTree::fromXml(*xml);
        params = root.getChildWithName(apvts.state.getType());
        bass   = root.getChildWithName("BASS");
    } else if (xml->hasTagName(apvts.state.getType())) {
        params = juce::ValueTree::fromXml(*xml); // legacy: bare parameter tree
    }

    auto restoredArp = bassArpDefaults();
    arpFromVar(juce::JSON::parse(bass.getProperty("arp").toString()), restoredArp);
    setArpSettings(restoredArp);
    setSeqEnabled((bool)bass.getProperty("seqOn", true));
    if (bass.isValid()) {
        juce::MemoryOutputStream raw;
        if (juce::Base64::convertFromBase64(raw, bass.getProperty("patterns", "").toString())
            && raw.getDataSize() == patterns_.size())
            std::memcpy(patterns_.data(), raw.getData(), patterns_.size());
        juce::StringArray chainStr;
        chainStr.addTokens(bass.getProperty("chain", "").toString(), ",", "");
        std::vector<int> c;
        for (const auto& s : chainStr)
            if (s.trim().isNotEmpty())
                c.push_back(juce::jlimit(0, BL_NPATTERNS - 1, s.getIntValue()));
        const int bars = juce::jlimit(1, BL_NPATTERNS, (int)c.size());
        chain_.resize((size_t)bars);
        std::iota(chain_.begin(), chain_.end(), 0);
        editPattern_ = juce::jlimit(0, BL_NPATTERNS - 1,
                                    (int)bass.getProperty("editPattern", 0));
    } else {
        // Legacy bare-PARAMS restore: reset sequencer patterns/chain cleanly so
        // stale sequence content from a prior session does not leak through.
        auto empty = makeEmptyBassPatterns();
        std::copy(empty.begin(), empty.end(), patterns_.begin());
        chain_ = { 0 };
        editPattern_ = 0;
    }
    {   // melodic POLY (absent in older states = off)
        fable::SequenceRhythm restored;
        if (bass.isValid() && bass.hasProperty("sequenceRhythm"))
            fable::sequenceRhythmFromVar(juce::JSON::parse(bass.getProperty("sequenceRhythm").toString()), restored);
        seqRhythm_ = restored;
    }
    shareSeqState(true, true, true);
    pushCmd(CmdPanic, 0, 0);

    if (params.isValid()) {
        sanitizeApvtsTree(params);
        apvts.replaceState(params);
        const auto& info = bassParamInfo();
        for (int i = 0; i < BL_NUM_PARAMS; ++i) {
            if (!rawParams_[(size_t)i]) continue;
            const auto& d = info[(size_t)i];
            const float v = rawParams_[(size_t)i]->load(std::memory_order_relaxed);
            if (!std::isfinite(v) || v < d.min || v > d.max) {
                if (auto* param = apvts.getParameter(d.pid)) {
                    const float clamped = std::isfinite(v) ? juce::jlimit(d.min, d.max, v) : d.def;
                    const float norm = (d.kind == Kind::Bool) ? (clamped > 0.5f ? 1.0f : 0.0f)
                                     : (d.kind == Kind::Enum) ? param->convertTo0to1(clamped)
                                     : valueToNorm(d, clamped);
                    param->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, norm));
                }
            }
        }
    }
    pushCmd(CmdSnapParams, 0, 0);     // Finding J1: a session load is not an automation move
}

// ---- editor -------------------------------------------------------------------

juce::AudioProcessorEditor* BassAudioProcessor::createEditor() {
    return new BassEditor(*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() {
    return new BassAudioProcessor();
}
