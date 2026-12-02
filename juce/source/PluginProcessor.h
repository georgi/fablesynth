#pragma once

#include "agent/FableAgent.h"

#include <juce_audio_processors/juce_audio_processors.h>
#include "dsp/Engine.h"
#include "dsp/AutomationTelemetry.h"
#include "dsp/Fx.h"
#include "dsp/Params.h"
#include "dsp/Presets.h"
#include "dsp/UserTables.h"
#include "ui/ProgramDirty.h"
#include "ui/BrowserParams.h"
#include "ui/WtUiModel.h"
#include <limits>
#include "ui/StepEditOps.h"

// FableSynth VST/AU processor. Owns the JUCE-independent DSP core (Engine + Fx)
// and bridges the APVTS parameter tree + MIDI to it.
class FableAudioProcessor : public juce::AudioProcessor {
public:
    FableAudioProcessor();
    ~FableAudioProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override { agentOutputMeter_.reset(); }
    void reset() override;
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlockBypassed(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "FableSynth WT-1"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 6.0; }

    int getNumPrograms() override { return (int)fable::factoryPresets().size(); }
    int getCurrentProgram() override { return currentProgram; }
    void setCurrentProgram(int index) override;
    const juce::String getProgramName(int index) override;
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    fable::FableAgent& getAgent();
    juce::AudioProcessorValueTreeState apvts;

    // Edited-since-preset-load flag for the header's dirty dot.
    bool isProgramDirty() const { return programDirty_.isDirty(); }

    // ---- preset browser (message thread) ----
    // Snapshot = every parameter's plain value + the program index + the dirty
    // flag. restoreSound() also serves VARY (same program, edited values, dirty).
    std::vector<float> captureParamValues();
    void restoreSound(int program, const std::vector<float>& values, bool dirty);
    // Audition note on the lock-free command FIFO; bypasses the arp.
    void auditionNote(int note, bool on);
    bool isHostPlaying() const { return hostPlaying.load(std::memory_order_relaxed); }
    fable::FxTelemetry fxTelemetry() const { return fx.telemetry(); }
    const fable::DetectorTrace& compTrace() const { return fx.compTrace(); }

    // ---- wavetable visualization feed (read on the message thread) ----
    // The live modulated frame position per oscillator is published from the
    // audio thread via atomics (-1 = idle).
    float getVizPos(int osc) const { return (osc == 0 ? vizPosA : vizPosB).load(std::memory_order_relaxed); }
    int getTablesGeneration() const { return tablesGen.load(std::memory_order_relaxed); }

    // Live route sum for a MOD_DESTS index (engine vizMod, published per block).
    // NaN while idle / no routed voice — the knob live dots hide on NaN, so a
    // released note never leaves a stale frozen indicator (web telemetry parity).
    float getLiveMod(int dest) const {
        if (dest <= 0 || dest >= fable::NUM_MOD_DESTS
            || !liveModAny_.load(std::memory_order_relaxed))
            return std::numeric_limits<float>::quiet_NaN();
        return liveMod_[(size_t)dest].load(std::memory_order_relaxed);
    }

    // Full transport snapshot for the LFO displays (tempo + position + running).
    // The synced-LFO dot tracks ppq while playing so it sits on the beat grid.
    HostTransport getTransport() const {
        return { hostBpm.load(std::memory_order_relaxed), hostPpq.load(std::memory_order_relaxed), hostPlaying.load(std::memory_order_relaxed) };
    }

    // ---- table addressing (procedural slots 0..5, then user tables) ----
    // The oscillator TABLE param is an index into this combined space. Returns
    // nullptr for an empty user slot so callers can fall back / draw nothing.
    int  numTables() const { return (int)tables.size() + (int)userTables.size(); }
    const fable::GeneratedTable* tableAt(int idx) const;
    juce::String tableName(int idx) const;

    // ---- user wavetables (import / draw), all on the message thread ----
    // Source-of-truth pool; persisted in plugin state and pushed to the engine.
    const std::vector<fable::UserTable>& getUserTables() const { return userTables; }
    int  maxUserTables() const { return fable::MAX_USER_TABLES; }
    // Add a freshly built table; returns its combined table index (or -1 if full).
    int  addUserTable(fable::UserTable table);
    void deleteUserTable(int poolIndex);
    // Load an imported preset (serumimport JSON): its tables go into pool
    // slots reserved for imported presets (reused in place, so the user's own
    // tables keep their indices), then every parameter is set. key identifies
    // the preset for the browser; empty on failure with error set.
    bool loadImportedPreset(const juce::String& key, const std::vector<std::pair<std::string, float>>& params,
                            const std::vector<fable::UserTable>& presetTables, juce::String& error);
    const juce::String& loadedImportedKey() const { return importedKey_; }
    void renameUserTable(int poolIndex, std::string name);
    void updateUserTable(int poolIndex, fable::UserTable u); // in-place replace, keeps index
    int  duplicateUserTable(int poolIndex);   // returns new combined index, or -1
    int  duplicateFactoryTable(int factoryIndex); // returns new combined index, or -1
    const std::vector<fable::TablePtr>& factoryTables() const { return tables; }

    // ---- HUD feeds (scope / spectrum / voices / MIDI led) ----
    int    getVoiceCount() const { return voiceCount.load(std::memory_order_relaxed); }
    bool   getMidiActive() const { return midiGlow.load(std::memory_order_relaxed) > 0; }
    double getCurrentSr()  const { return currentSr.load(std::memory_order_relaxed); }
    // Copy the most recent n post-FX mono samples (oldest -> newest) into dst.
    void   readScope(float* dst, int n) const;
    // Post-FX output (MAIN for DR-1) as a lock-free stereo stream for
    // auto-EQ and other message-thread analysis (dsp/AnalysisTap.h).
    const fable::ProgramTap& outputTap() const { return *outputTap_; }

    // ---- note sequencer (BL-1 conventions) --------------------------------
    // Transport: message thread -> engine via a lock-free command FIFO.
    void setSeqPlaying(bool on);
    fable::ArpSettings getArpSettings() const { return arpSettings_; }
    void setArpSettings(const fable::ArpSettings& a) { arpSettings_ = a; arpMailbox_.publish(a); }
    fable::ArpSettings getLiveArp() const { arpLiveMailbox_.consume(arpLive_, arpLiveVersion_); return arpLive_; }
    void clearArpKeys() { pushCmd(CmdArpClear); }
    void arpKeyInput(int note, bool on) { if (note >= 0 && note < 128) pushCmd((on ? CmdArpKeyOn : CmdArpKeyOff) + note); }
    const std::vector<fable::AutoLane>& sequenceAutomation() const { return automation_; }
    void setSequenceAutomation(const std::vector<fable::AutoLane>&,bool history=true);
    void pushAutomationUndo() { automationHistory_.push(automation_); }
    void undoAutomation();
    void redoAutomation();
    float liveFilterCut(const juce::String& id) const {
        const int index = id == "filter.cutoff" ? 0 : id == "filter2.cutoff" ? 1 : -1;
        const float v = index < 0 ? -1.0f : liveFilterCut_[(size_t)index].load(std::memory_order_relaxed);
        return v > 0 ? v : std::numeric_limits<float>::quiet_NaN();
    }
    float liveAutomation(const juce::String& id) const { return automationTelemetry_.value(fable::idFromString(id.toStdString())); }
    double automationSteps() const { return automationSteps_.load(std::memory_order_relaxed); }
    bool isSeqPlaying() const { return seqPlaying_.load(std::memory_order_relaxed); }
    bool isSeqEnabled() const { return seqEnabled_.load(std::memory_order_relaxed); }
    void setSeqEnabled(bool on) { seqEnabled_.store(on, std::memory_order_relaxed); }
    int  getCurrentStep() const { return curStep_.load(std::memory_order_relaxed); }      // -1 stopped
    int  getCurrentPattern() const { return curPattern_.load(std::memory_order_relaxed); }
    bool isHostSynced() const { return hostSynced_.load(std::memory_order_relaxed); }     // host reported a tempo
    double getHostBpm() const { return hostSeqBpm_.load(std::memory_order_relaxed); }
    // Patterns / chain / rhythm / automation are owned by the message thread;
    // every edit publishes a complete snapshot through a lock-free triple buffer
    // that the audio thread acquires without locks or allocations.
    fable::NoteSeqStep getSeqStep(int pattern, int step) const;
    void setSeqStep(int pattern, int step, const fable::NoteSeqStep& s);
    const std::vector<int>& getChain() const { return chain_; }
    void setChain(std::vector<int> c);
    // Melodic POLY (web store sequenceRhythm): persisted with the sequence.
    fable::SequenceRhythm getSequenceRhythm() const { return seqRhythm_; }
    void setSequenceRhythm(const fable::SequenceRhythm&, bool markEdited = true);
    int  getEditPattern() const { return editPattern_; }
    void setEditPattern(int p);

private:
    static_assert(std::atomic<float>::is_always_lock_free);
    static_assert(std::atomic<double>::is_always_lock_free);
    static_assert(std::atomic<int>::is_always_lock_free);
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

    fable::AudioMeter agentOutputMeter_;
    std::unique_ptr<fable::FableAgent> agent_;
    std::atomic<std::uint64_t> agentStateGeneration_ { 0 };
    juce::AudioProcessorValueTreeState::ParameterLayout createLayout();
    void pushCmd(int type);
    void publishSeqSnapshot();
    void shareSeqState(bool patterns, bool chain);

    // Rebuild the engine's table set from procedural + user tables (message thread).
    void rebuildEngineTables();

    fable::Engine engine;
    fable::Fx fx;
    // Message-thread timer that drains retired wavetable sets once the audio
    // thread has moved past their retirement epoch, then stops until needed.
    struct RetiredTableReclaimer final : juce::Timer {
        explicit RetiredTableReclaimer(fable::Engine& e) : engine_(e) {}
        void timerCallback() override {
            engine_.collectRetiredTables();
            if (engine_.retiredTableSetCount() == 0) stopTimer();
        }
        fable::Engine& engine_;
    };
    RetiredTableReclaimer tableReclaimer_{engine};

    std::vector<fable::TablePtr> tables;         // procedural tables (+ viz frames)
    std::vector<fable::UserTable> userTables;    // imported / drawn tables
    std::atomic<int> tablesGen{0};
    std::atomic<float> vizPosA{-1.0f}, vizPosB{-1.0f};
    std::array<std::atomic<float>, fable::NUM_MOD_DESTS> liveMod_{};
    std::array<std::atomic<float>,2> liveFilterCut_{{-1.0f,-1.0f}};
    std::atomic<bool> liveModAny_{false};
    std::atomic<float> hostBpm{120.0f};
    std::atomic<double> hostPpq{0.0};
    std::atomic<bool> hostPlaying{false};
    juce::AudioBuffer<float> scratchR; // mono-output downmix scratch

    // Latency-preserving dry delay line + 7 ms linear bypass crossfade.
    std::vector<float> bypassDelayL_, bypassDelayR_;
    int bypassDelayLen_ = 0;
    int bypassDelayW_ = 0;
    float bypassWet_ = 1.0f;
    float bypassStep_ = 1.0f / 336.0f;
    juce::AudioBuffer<float> bypassDryScratch_;
    inline void stepBypassDelay(float inL, float inR, float& outL, float& outR) noexcept {
        if (bypassDelayLen_ <= 0) { outL = inL; outR = inR; return; }
        const size_t w = (size_t)bypassDelayW_;
        outL = bypassDelayL_[w];
        outR = bypassDelayR_[w];
        bypassDelayL_[w] = inL;
        bypassDelayR_[w] = inR;
        if (++bypassDelayW_ >= bypassDelayLen_) bypassDelayW_ = 0;
    }

    // HUD feeds
    static constexpr int kScopeSize = 4096; // power of two
    std::array<std::atomic<float>, kScopeSize> scopeBuf{};
    std::unique_ptr<fable::ProgramTap> outputTap_ = std::make_unique<fable::ProgramTap>();
    std::atomic<int> scopeW{0};
    std::atomic<int> voiceCount{0};
    std::atomic<int> midiGlow{0};
    std::atomic<double> currentSr{48000.0};
    std::array<std::atomic<float>*, fable::NUM_PARAMS> rawParams{};
    int currentProgram = 0;
    std::vector<int> importedSlots_;   // user-table pool slots owned by imported presets
    juce::String importedKey_;         // imported preset loaded now (empty: a factory program)
    bool prepared = false;
    fui::ProgramDirtyTracker programDirty_{*this};

    // ---- note sequencer bridge (BassAudioProcessor scheme) ----
    enum CmdType { CmdPlay = 0, CmdStop, CmdPanic, CmdArpClear, CmdArpKeyOn = 128, CmdArpKeyOff = 256,
                   CmdAuditionOn = 384, CmdAuditionOff = 512 };
    fable::ArpSettings arpSettings_;
    fable::ArpMailbox arpMailbox_;
    fable::ArpInput arpInput_;
    uint32_t arpVersion_ = 0;
    fable::ArpMailbox arpLiveMailbox_;
    mutable fable::ArpSettings arpLive_;
    mutable uint32_t arpLiveVersion_ = 0;
    void applyArp() { engine.setArp(arpInput_.pattern(engine.seqChainLength())); engine.setSeqScale(arpInput_.settings.enabled ? fable::ScaleMap {} : fable::scaleMap(arpInput_.settings, engine.seqChainLength())); arpLiveMailbox_.publish(arpInput_.snapshot()); }
    // Audio thread: a MIDI performance controller sets its source parameter.
    void setPerformanceParam(int pid, float v) {
        if (auto* raw = rawParams[(size_t)pid]) raw->store(v, std::memory_order_relaxed);
        engine.paramTargets()[(size_t)pid] = v;
    }
    juce::AbstractFifo cmdFifo_{64};
    std::array<int, 64> cmds_{};

    // sequencer content — message-thread source of truth + lock-free triple buffer
    std::vector<uint8_t> patterns_ = fable::makeEmptySeqPatterns();
    std::vector<int> chain_{0};
    fable::SequenceRhythm seqRhythm_{};
    std::vector<fable::AutoLane> automation_;
    fable::StepEditHistory<std::vector<fable::AutoLane>> automationHistory_{50};
    std::shared_ptr<const fable::AutoBank> compiledAuto_;
    uint64_t patternsRev_ = 0, chainRev_ = 0, rhythmRev_ = 0, autoRev_ = 0;
    uint64_t appliedPatternsRev_ = 0, appliedChainRev_ = 0, appliedRhythmRev_ = 0, appliedAutoRev_ = 0;
    // Single producer (message thread), single consumer (audio). Each owns one
    // slot; acq_rel exchange hands off the middle slot. The audio thread only
    // reads automation.get() and never touches the shared_ptr refcount, so all
    // AutoBank deallocation happens strictly on the message thread.
    struct SeqSnapshot {
        std::array<uint8_t, fable::SEQ_PATTERN_BYTES> patterns{};
        std::array<int, fable::SEQ_NPATTERNS> chain{0};
        int chainSize = 1;
        fable::SequenceRhythm rhythm{};
        std::shared_ptr<const fable::AutoBank> automation;
        uint64_t patternsRev = 0, chainRev = 0, rhythmRev = 0, autoRev = 0;
    };
    std::array<SeqSnapshot, 3> seqSnapshots_{};
    static constexpr unsigned kSeqDirty = 4;
    std::atomic<unsigned> seqMiddle_{1};
    unsigned seqWrite_ = 2, seqRead_ = 0;

    void shareAutomation();
    std::atomic<double> automationSteps_{-1};
    fable::AutomationTelemetry<fable::NUM_PARAMS> automationTelemetry_;
    int editPattern_ = 0;

    // atomics published from the audio thread
    std::atomic<bool> seqPlaying_{false};
    std::atomic<bool> seqEnabled_{true};   // SEQUENCER tab LED
    std::atomic<int> curStep_{-1}, curPattern_{0};
    std::atomic<bool> hostSynced_{false};
    std::atomic<double> hostSeqBpm_{0.0};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FableAudioProcessor)
};

// Thin standalone UI adapter. It owns no state and must not outlive proc.
class StandaloneWtUiModel final : public fui::WtUiModel {
public:
    explicit StandaloneWtUiModel(FableAudioProcessor& p) : proc(p) {}
    fui::ParameterSource parameters() override;
    fable::FxTelemetry fxTelemetry(int, int) const override { return proc.fxTelemetry(); }
    fui::DeviceUiCapabilities capabilities() const override { return {}; }
    fui::AutoEqSource autoEqSource(int) const override { return { &proc.outputTap(), false, "lead", {} }; }
    fui::AutoCompSource autoCompSource(int) const override { return { &proc.compTrace(), "level", {} }; }
    double analysisSampleRate() const override { return proc.getSampleRate() > 0 ? proc.getSampleRate() : 48000; }
    std::optional<double> analysisTempo() const override {
        return hostSynced() ? std::optional<double>(hostBpm()) : std::nullopt;
    }
    fable::ArpSettings arpSettings() const override { return proc.getArpSettings(); }
    void setArpSettings(const fable::ArpSettings& a) override { proc.setArpSettings(a); }
    fable::ArpSettings arpLiveSettings() const override { return proc.getLiveArp(); }
    bool seqEnabled() const override { return proc.isSeqEnabled(); }
    void setSeqEnabled(bool on) override { proc.setSeqEnabled(on); }
    bool supportsSequencePoly() const override { return true; }
    fui::SeqPolySettings sequencePoly() const override {
        const auto r = proc.getSequenceRhythm();
        fui::SeqPolySettings out; out.enabled = r.enabled; out.fit = r.fit; out.steps = r.steps;
        out.rotation = r.rotation; out.cycleBeats = r.cycleBeats; return out;
    }
    void setSequencePoly(const fui::SeqPolySettings& p) override {
        fable::SequenceRhythm r; r.enabled = p.enabled; r.fit = p.fit; r.steps = p.steps;
        r.rotation = p.rotation; r.cycleBeats = p.cycleBeats; proc.setSequenceRhythm(r);
    }
    void clearArpKeys() override { proc.clearArpKeys(); }
    void arpKeyInput(int n, bool on) override { proc.arpKeyInput(n, on); }
    bool programDirty() const override;
    int currentProgram() const override;
    int numPrograms() const override;
    juce::String programName(int) const override;
    void selectProgram(int) override;
    int numTables() const override;
    const fable::GeneratedTable* tableAt(int) const override;
    juce::String tableName(int) const override;
    int tablesGeneration() const override;
    float vizPosition(int) const override;
    int voiceCount() const override;
    bool midiActive() const override;
    double sampleRate() const override;
    void readScope(float*, int) const override;
    bool hostSynced() const override;
    double hostBpm() const override;
    bool sequencerPlaying() const override;
    void setSequencerPlaying(bool) override;
    int currentStep() const override;
    int currentPattern() const override;
    int editPattern() const override;
    void setEditPattern(int) override;
    fable::NoteSeqStep sequenceStep(int, int) const override;
    void setSequenceStep(int, int, const fable::NoteSeqStep&) override;
    const std::vector<int>& chain() const override;
    void setChain(std::vector<int>) override;
    const std::vector<fable::UserTable>& userTables() const override;
    const std::vector<std::shared_ptr<const fable::GeneratedTable>>& factoryTables() const override;
    int maxUserTables() const override;
    int addUserTable(fable::UserTable) override;
    void deleteUserTable(int) override;
    void renameUserTable(int, std::string) override;
    void updateUserTable(int, fable::UserTable) override;
    int duplicateUserTable(int) override;
    int duplicateFactoryTable(int) override;
    int clipBars() const override { return fable::SEQ_NPATTERNS; }
private:
    FableAudioProcessor& proc;
};
