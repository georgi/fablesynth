#pragma once

#include "../agent/FableAgent.h"

#include <juce_audio_processors/juce_audio_processors.h>
#include "dsp/BassEngine.h"
#include "dsp/BassFx.h"
#include "dsp/BassParams.h"
#include "dsp/BassPatches.h"
#include "../ui/ProgramDirty.h"
#include "../ui/BrowserParams.h"

#include <array>
#include <atomic>
#include <vector>

// FableSynth BL-1 VST/AU processor. Owns the JUCE-independent DSP core
// (BassEngine + BassFx) and bridges the APVTS parameter tree, MIDI notes
// (mono last-note audition around root C2 = 36), host tempo/transport, and
// the stereo output to it.
//
// Threading model (mirrors DrumAudioProcessor):
//  - Parameters flow through APVTS raw-value atomics, copied into the engine's
//    flat array at the top of every processBlock.
//  - UI actions (keyboard audition, transport, panic) go through a lock-free
//    command FIFO drained in processBlock.
//  - Patterns/chain/rhythm are owned by the message thread; edits publish into
//    a lock-free triple buffer that processBlock acquires with one atomic
//    exchange (never blocks or allocates on the audio thread).
//  - Step/note/viz/tempo feedback is published as atomics after render.
class BassAudioProcessor : public juce::AudioProcessor {
public:
    BassAudioProcessor();
    ~BassAudioProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override { agentOutputMeter_.reset(); }
    void reset() override;
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlockBypassed(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "FableSynth BL-1"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 6.0; }

    int getNumPrograms() override { return (int)fable::bassFactoryPatches().size(); }
    int getCurrentProgram() override { return currentProgram_; }
    void setCurrentProgram(int index) override;   // patch onto APVTS + patterns/chain
    const juce::String getProgramName(int index) override;
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    fable::FableAgent& getAgent();
    juce::AudioProcessorValueTreeState apvts;

    // Edited-since-patch-load flag for the header's dirty dot.
    bool isProgramDirty() const { return programDirty_.isDirty(); }

    // ---- preset browser (message thread) ----
    // A patch is params + patterns + chain, so a snapshot restores all of them,
    // the program index and the dirty flag. restoreSound() also serves VARY.
    std::vector<float> captureParamValues();
    void restoreSound(int program, const std::vector<float>& values, const std::vector<uint8_t>& patterns,
                      int chainBars, int editPattern, bool dirty);
    bool isHostPlaying() const { return hostPlaying_.load(std::memory_order_relaxed); }

    // ---- audition / transport (message thread -> engine via the command FIFO) ----
    void noteOn(int semi, float vel);             // UI keyboard audition
    void noteOff(int semi);
    void setSeqPlaying(bool on);
    bool isSeqPlaying() const { return seqPlaying_.load(std::memory_order_relaxed); }
    bool isSeqEnabled() const { return seqEnabled_.load(std::memory_order_relaxed); }
    void setSeqEnabled(bool on) { seqEnabled_.store(on, std::memory_order_relaxed); }
    int  getCurrentStep() const { return curStep_.load(std::memory_order_relaxed); }      // -1 stopped
    int  getCurrentPattern() const { return curPattern_.load(std::memory_order_relaxed); }
    int  getCurrentSemi() const { return curSemi_.load(std::memory_order_relaxed); }      // -100 = idle
    bool isHostSynced() const { return hostSynced_.load(std::memory_order_relaxed); }     // host reported a tempo
    double getHostBpm() const { return hostBpm_.load(std::memory_order_relaxed); }

    // ---- patterns / chain (message thread) ----
    fable::BassSeqStep getSeqStep(int pattern, int step) const;
    void setSeqStep(int pattern, int step, const fable::BassSeqStep& s);
    const std::vector<int>& getChain() const { return chain_; }
    void setChain(std::vector<int> c);
    // Melodic POLY (web store sequenceRhythm): persisted with the sequence.
    fable::SequenceRhythm getSequenceRhythm() const { return seqRhythm_; }
    void setSequenceRhythm(const fable::SequenceRhythm&);
    int  getEditPattern() const { return editPattern_; }
    void setEditPattern(int p);
    fable::ArpSettings getArpSettings() const { return arpSettings_; }
    void setArpSettings(const fable::ArpSettings& a) { arpSettings_ = a; arpMailbox_.publish(a); }
    fable::ArpSettings getLiveArp() const { arpLiveMailbox_.consume(arpLive_, arpLiveVersion_); return arpLive_; }
    void clearArpKeys() { pushCmd(CmdArpClear, 0, 0); }

    // Decision-6: bulk pattern-buffer access for StepEditOps.h range/pattern
    // ops and the view's undo history (mirrors the per-step accessors above).
    std::vector<uint8_t> getPatternBytes() const;
    void setPatternBytes(const std::vector<uint8_t>& bytes);

    // ---- tables (the 6 WT-1 procedurals) ----
    int numTables() const { return (int)tables_.size(); }
    const fable::GeneratedTable* tableAt(int idx) const;

    // ---- HUD feeds ----
    void  readScope(float* dst, int n) const;         // post-FX ring buffer
    // Post-FX output (MAIN for DR-1) as a lock-free stereo stream for
    // auto-EQ and other message-thread analysis (dsp/AnalysisTap.h).
    const fable::ProgramTap& outputTap() const { return *outputTap_; }
    float getVizPos() const { return vizPos_.load(std::memory_order_relaxed); }
    float getVizEnv() const { return vizEnv_.load(std::memory_order_relaxed); }
    float getVizFenv() const { return vizFenv_.load(std::memory_order_relaxed); }
    float getVizCut() const { return vizCut_.load(std::memory_order_relaxed); }
    bool  getVizGate() const { return vizGate_.load(std::memory_order_relaxed); }
    bool  getMidiActive() const { return midiGlow_.load(std::memory_order_relaxed) > 0; }
    double getCurrentSr() const { return currentSr_.load(std::memory_order_relaxed); }
    fable::FxTelemetry fxTelemetry() const { return fx.telemetry(); }
    const fable::DetectorTrace& compTrace() const { return fx.compTrace(); }

private:
    fable::AudioMeter agentOutputMeter_;
    std::unique_ptr<fable::FableAgent> agent_;
    std::atomic<std::uint64_t> agentStateGeneration_ { 0 };
    juce::AudioProcessorValueTreeState::ParameterLayout createLayout();
    void pushCmd(int type, int a, float v);
    void shareSeqState(bool patterns, bool chain, bool rhythm = false);

    fable::BassEngine engine;
    struct TableDrainTimer final : juce::Timer {
        fable::BassEngine& eng;
        explicit TableDrainTimer(fable::BassEngine& e) : eng(e) {}
        void timerCallback() override { eng.collectRetiredTables(); }
    };
    TableDrainTimer tableDrainTimer_{engine};
    fable::ArpSettings arpSettings_ = fable::bassArpDefaults();
    fable::ArpMailbox arpMailbox_;
    fable::ArpInput arpInput_;
    uint32_t arpVersion_ = 0;
    fable::ArpMailbox arpLiveMailbox_;
    mutable fable::ArpSettings arpLive_ = fable::bassArpDefaults();
    mutable uint32_t arpLiveVersion_ = 0;
    void applyArp() { engine.setArp(arpInput_.pattern(engine.chainLength())); engine.setSeqScale(arpInput_.settings.enabled ? fable::ScaleMap {} : fable::scaleMap(arpInput_.settings, engine.chainLength())); arpLiveMailbox_.publish(arpInput_.snapshot()); }
    fable::BassFx fx;
    fable::BassParamArray lastFxParams_{};
    bool fxParamsPrimed_ = false;
    std::vector<fable::TablePtr> tables_;

    std::array<std::atomic<float>*, fable::BL_NUM_PARAMS> rawParams_{};

    // command FIFO (message thread -> audio thread)
    enum CmdType { CmdNoteOn = 0, CmdNoteOff, CmdPlay, CmdStop, CmdPanic, CmdSnapParams, CmdArpClear };
    struct Cmd { int type = 0; int a = 0; float v = 0; };
    juce::AbstractFifo cmdFifo_{64};
    std::array<Cmd, 64> cmds_{};

    // sequencer content — message-thread source of truth + lock-free triple buffer
    std::array<uint8_t, fable::BL_PATTERN_BYTES> patterns_{};
    std::vector<int> chain_{0};
    fable::SequenceRhythm seqRhythm_{};
    struct SeqSnapshot {
        std::array<uint8_t, fable::BL_PATTERN_BYTES> patterns{};
        std::array<int, fable::BL_NPATTERNS> chain{};
        int chainSize = 1;
        fable::SequenceRhythm rhythm{};
        uint32_t patternsRev = 0;
        uint32_t chainRev = 0;
        uint32_t rhythmRev = 0;
    };
    // Single producer (message thread), single consumer (audio). Each owns
    // one slot; exchange hands off the middle slot without locking or allocating.
    std::array<SeqSnapshot, 3> seqSnapshots_{};
    static constexpr unsigned kSeqDirty = 4;
    std::atomic<unsigned> seqMiddle_{1};
    unsigned seqWrite_ = 2, seqRead_ = 0;
    uint32_t patternsRev_ = 0, chainRev_ = 0, rhythmRev_ = 0;
    uint32_t appliedPatternsRev_ = 0, appliedChainRev_ = 0, appliedRhythmRev_ = 0;
    void publishSequenceRhythm(const fable::SequenceRhythm&);

    int editPattern_ = 0;
    int currentProgram_ = 0;
    fui::ProgramDirtyTracker programDirty_{*this};

    // atomics published from the audio thread
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);
    static_assert(std::atomic<int>::is_always_lock_free);
    static_assert(std::atomic<float>::is_always_lock_free);
    static_assert(std::atomic<double>::is_always_lock_free);
    std::atomic<bool> seqPlaying_{false};
    std::atomic<bool> seqEnabled_{true};   // SEQUENCER tab LED
    std::atomic<int> curStep_{-1}, curPattern_{0}, curSemi_{-100};
    std::atomic<bool> hostSynced_{false}, hostPlaying_{false};
    std::atomic<double> hostBpm_{0.0};
    std::atomic<float> vizPos_{-1.0f}, vizEnv_{0.0f}, vizFenv_{0.0f}, vizCut_{-1.0f};
    std::atomic<bool> vizGate_{false};
    std::atomic<int> midiGlow_{0};
    std::atomic<double> currentSr_{48000.0};

    static constexpr int kScopeSize = 4096; // power of two
    std::array<std::atomic<float>, kScopeSize> scopeBuf_{};
    std::unique_ptr<fable::ProgramTap> outputTap_ = std::make_unique<fable::ProgramTap>();
    std::atomic<int> scopeW_{0};

    // Pre-allocated stereo scratch (mono-host R backing + bypass crossfade wet buffer)
    // and latency-matched dry delay for click-free processBlockBypassed().
    juce::AudioBuffer<float> scratch_;
    fable::DelayLine bypassDelayL_, bypassDelayR_;
    enum class BypassState { Uninitialized, Active, Bypassed };
    BypassState bypassState_ = BypassState::Uninitialized;
    float bypassWet_ = 1.0f;
    float bypassFadeStep_ = 1.0f / 336.0f;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(BassAudioProcessor)
};
