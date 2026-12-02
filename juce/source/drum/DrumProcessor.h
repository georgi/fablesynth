#pragma once

#include "../agent/FableAgent.h"

#include <juce_audio_processors/juce_audio_processors.h>
#include "dsp/DrumEngine.h"
#include "dsp/DrumKits.h"
#include "dsp/DrumParams.h"
#include "dsp/DrumRhythm.h"
#include "ui/DrumUiModel.h"
#include "../dsp/UserTables.h"
#include "../ui/ProgramDirty.h"
#include "../ui/BrowserParams.h"
#include "../ui/StepEditOps.h"

#include <array>
#include <atomic>
#include <vector>

// FableSynth DR-1 VST/AU processor. Owns the JUCE-independent DSP core
// (DrumEngine, including one FX chain per pad) and bridges the APVTS parameter tree, MIDI pads
// (notes 36-51), host tempo, and the 5-bus multi-out (MAIN + AUX 1-4) to it.
//
// Threading model (mirrors FableAudioProcessor):
//  - Parameters flow through APVTS raw-value atomics, copied into the engine's
//    flat array at the top of every processBlock.
//  - UI actions (pad audition, transport, pad selection) go through a
//    lock-free command FIFO drained in processBlock.
//  - Patterns/chain are owned by the message thread; edits copy the whole
//    state into a fixed triple buffer. The audio thread acquires the latest
//    complete snapshot with one exchange, without locking or allocating.
//  - Step/pattern/hit/viz/tempo feedback is published as atomics after render.
class DrumAudioProcessor : public juce::AudioProcessor, private juce::Timer {
public:
    DrumAudioProcessor();
    ~DrumAudioProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override { agentOutputMeter_.reset(); }
    void reset() override;
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlockBypassed(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "FableSynth DR-1"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 6.0; }

    int getNumPrograms() override { return (int)fable::factoryKits().size(); }
    int getCurrentProgram() override { return currentProgram_; }
    void setCurrentProgram(int index) override;   // apply kit sounds + pad names; keep sequence
    const juce::String getProgramName(int index) override;
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    fable::FableAgent& getAgent();
    juce::AudioProcessorValueTreeState apvts;

    // Edited-since-kit-load flag for the header's dirty dot.
    bool isProgramDirty() const { return programDirty_.isDirty(); }

    // ---- preset browser (message thread) ----
    // A kit snapshot restores every parameter, the pad names, the program index
    // and the dirty flag; the sequence stays. A pad snapshot restores the given
    // absolute parameter values; pad VARY also goes through restorePadFields().
    std::vector<float> captureParamValues();
    void restoreKit(int program, const std::vector<float>& values,
                    const std::array<juce::String, fable::DR_NPADS>& names, bool dirty);
    void restorePadFields(const std::vector<std::pair<int, float>>& fields, bool dirty);
    bool isHostPlaying() const { return hostPlaying_.load(); }

    // ---- pads / transport (message thread -> engine via the command FIFO) ----
    void triggerPad(int pad, float vel);              // UI audition
    void setSeqPlaying(bool on);
    bool isSeqPlaying() const { return seqPlaying_.load(); }
    int  getCurrentStep() const { return curStep_.load(); }      // -1 stopped
    int  getCurrentPattern() const { return curPattern_.load(); }
    uint32_t consumeHitFlags() { return hitFlags_.exchange(0); } // bit i = pad i
    bool isHostSynced() const { return hostSynced_.load(); }     // host reported a tempo
    double getHostBpm() const { return hostBpm_.load(); }

    // ---- patterns / chain / names / selection (message thread) ----
    uint8_t getStep(int pattern, int pad, int step) const;
    void    setStep(int pattern, int pad, int step, uint8_t v);  // 0/1/2
    const std::vector<int>& getChain() const { return chain_; }
    void setChain(std::vector<int> c);
    uint32_t getSequenceContextRevision() const { return sequenceContextRevision_; }
    fui::DrumSequence getSequence() const;
    bool commitSequence(const fui::DrumSequence&);
    bool loadFactoryPatternPreset(int index);
    int getLanePosition(int pad) const { return lanePositions_[(size_t)pad].load(std::memory_order_relaxed) - 1; }
    void setDrumRhythm(const fable::DrumRhythm& rhythm);
    // Standalone sequence automation (web DrumAutomation.tsx): lanes span the
    // chain, follow POLY lanes, play on the DR-1 transport and persist in state.
    const std::vector<fable::AutoLane>& sequenceAutomation() const { return automation_; }
    void setSequenceAutomation(const std::vector<fable::AutoLane>&, bool history = true);
    void pushAutomationUndo() { automationHistory_.push(automation_); }
    void undoAutomation();
    void redoAutomation();
    double automationSteps() const { return automationSteps_.load(std::memory_order_relaxed); }
    void clearDrumRhythm();
    int  getEditPattern() const { return editPattern_; }
    void setEditPattern(int p);
    juce::String getPadName(int i) const;
    void setPadName(int i, juce::String n);
    int  getSelectedPad() const { return selectedPad_; }
    void setSelectedPad(int i);                       // notifies listeners
    juce::ChangeBroadcaster selectionBroadcaster;

    // Changes whenever an operation makes the currently displayed patch name
    // unknowable (pad selection, kit load, or host-state restore).
    uint32_t getPatchContextRevision() const { return patchContextRevision_.load(); }

    // Apply factory pad patch `index` to the selected pad via the APVTS
    // (same setValueNotifyingHost path as setCurrentProgram). out/choke and
    // other pads are untouched.
    void applyFactoryPatch(int index);

    // ---- tables (4 drum + 6 WT-1 procedural, then user slots) ----
    int numTables() const { return (int)tables_.size() + (int)userTables_.size(); }
    const fable::GeneratedTable* tableAt(int idx) const;
    juce::String tableName(int idx) const;
    // Import a user table and point the pad's OSC A at it; returns the
    // combined table index, or -1 when the pool is full.
    int addUserTableForPad(int pad, fable::UserTable t);
    const std::vector<fable::UserTable>& getUserTables() const { return userTables_; }
    int getTablesGeneration() const { return tablesGen_.load(); }

    // ---- HUD feeds ----
    void  readScope(float* dst, int n) const;         // MAIN post-FX ring buffer
    // Post-FX output (MAIN for DR-1) as a lock-free stereo stream for
    // auto-EQ and other message-thread analysis (dsp/AnalysisTap.h).
    const fable::ProgramTap& outputTap() const { return *outputTap_; }
    // KIT MIX capture and comp traces: see DrumEngine::padCapture/compTrace.
    void setPadCapture(bool on) { engine.setPadCapture(on); }
    const fable::PadCaptureTap& padCapture(int pad) const { return engine.padCapture(pad); }
    const fable::DetectorTrace& compTrace(int pad, int bus) const { return engine.compTrace(pad, bus); }
    float getVizPos(int osc) const { return (osc == 0 ? vizA_ : vizB_).load(); }
    float liveDrumFilter(const juce::String& id) const {
        const int pid=fable::drumIdFromString(id.toStdString());
        if (pid<0 || pid>=fable::DG_SEQ_BPM) return std::numeric_limits<float>::quiet_NaN();
        const int pad=pid/fable::DPAD_NFIELDS, field=pid%fable::DPAD_NFIELDS;
        const float cut=liveDrumFilter_[(size_t)pad][0].load(std::memory_order_relaxed);
        if (cut<=0) return std::numeric_limits<float>::quiet_NaN();
        return field==fable::DP_FLT_CUT ? cut : field==fable::DP_FLT_RES
            ? liveDrumFilter_[(size_t)pad][1].load(std::memory_order_relaxed) : std::numeric_limits<float>::quiet_NaN();
    }
    float getVizEnv() const { return vizEnv_.load(std::memory_order_relaxed); }
    bool  getMidiActive() const { return midiGlow_.load(std::memory_order_relaxed) > 0; }
    double getCurrentSr() const { return currentSr_.load(std::memory_order_relaxed); }
    fable::FxTelemetry fxTelemetry(int pad, int bus) const { return engine.fxTelemetry(pad, bus); }

private:
    void timerCallback() override;
    void ensureRetireTimer();
    void renderEngineSegments(juce::AudioBuffer<float>& buffer, juce::MidiBuffer* midi);

    fable::AudioMeter agentOutputMeter_;
    std::unique_ptr<fable::FableAgent> agent_;
    std::atomic<std::uint64_t> agentStateGeneration_ { 0 };
    juce::AudioProcessorValueTreeState::ParameterLayout createLayout();
    void rebuildEngineTables();
    void pushCmd(int type, int a, float v);
    void shareSeqState();   // copy message-thread seq state for the audio thread

    fable::DrumEngine engine;
    std::vector<fable::TablePtr> tables_;            // procedural: 4 drum + 6 WT-1
    std::vector<fable::UserTable> userTables_;       // imported tables
    std::atomic<int> tablesGen_{0};

    std::array<std::atomic<float>*, fable::DR_NUM_PARAMS> rawParams_{};

    // command FIFO (message thread -> audio thread)
    enum CmdType { CmdTrigger = 0, CmdPlay, CmdStop, CmdSelect };
    struct Cmd { int type = 0; int a = 0; float v = 0; };
    juce::AbstractFifo cmdFifo_{64};
    std::array<Cmd, 64> cmds_{};

    // sequencer content — message-thread source of truth + audio-side mirror
    static constexpr int kPatternBytes = fable::DR_NPATTERNS * fable::DR_NPADS * fable::DR_STEPS;
    std::array<uint8_t, kPatternBytes> patterns_{};
    std::vector<int> chain_{0};
    bool hasRhythm_ = false;
    fable::DrumRhythm rhythm_{};
    struct SeqSnapshot {
        std::array<uint8_t, kPatternBytes> patterns{};
        std::array<int, fable::DR_NPATTERNS> chain{};
        int chainSize = 1;
        bool hasRhythm = false;
        fable::DrumRhythm rhythm{};
        fable::AutoBank automation{};
    };
    std::vector<fable::AutoLane> automation_;
    fable::StepEditHistory<std::vector<fable::AutoLane>> automationHistory_{50};
    std::atomic<double> automationSteps_{-1};
    // Single producer (message thread), single consumer (audio). Each owns
    // one slot; exchange hands off the middle slot. The dirty bit coalesces
    // edits while audio is stopped without ever overwriting a reader's slot.
    std::array<SeqSnapshot, 3> seqSnapshots_{};
    static constexpr unsigned kSeqDirty = 4;
    std::atomic<unsigned> seqMiddle_{1};
    unsigned seqWrite_ = 2, seqRead_ = 0;
    static_assert(std::atomic<unsigned>::is_always_lock_free);

    std::array<juce::String, fable::DR_NPADS> padNames_;
    int selectedPad_ = 0;
    int editPattern_ = 0;
    int currentProgram_ = 0;
    std::atomic<uint32_t> patchContextRevision_{0};
    fui::ProgramDirtyTracker programDirty_{*this};

    // atomics published from the audio thread
    std::atomic<bool> seqPlaying_{false};
    uint32_t sequenceContextRevision_ = 0;
    uint16_t configuredLanes_ = 0;
    std::array<std::atomic<int>, 16> lanePositions_{};
    std::atomic<int> curStep_{-1}, curPattern_{0};
    std::atomic<uint32_t> hitFlags_{0};
    std::atomic<bool> hostSynced_{false}, hostPlaying_{false};
    std::atomic<double> hostBpm_{0.0};
    std::array<std::array<std::atomic<float>,2>,fable::DR_NPADS> liveDrumFilter_{};
    std::atomic<float> vizA_{-1.0f}, vizB_{-1.0f}, vizEnv_{0.0f};
    std::atomic<int> midiGlow_{0};
    std::atomic<double> currentSr_{48000.0};

    static constexpr int kScopeSize = 4096; // power of two
    std::array<std::atomic<float>, kScopeSize> scopeBuf_{};
    std::unique_ptr<fable::ProgramTap> outputTap_ = std::make_unique<fable::ProgramTap>();
    std::atomic<int> scopeW_{0};

    static_assert(std::atomic<bool>::is_always_lock_free);
    static_assert(std::atomic<int>::is_always_lock_free);
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    static_assert(std::atomic<float>::is_always_lock_free);
    static_assert(std::atomic<double>::is_always_lock_free);

    juce::AudioBuffer<float> scratch_; // backing for disabled AUX buses

    // Latency-preserving, click-free bypass delay + crossfade state.
    fable::DelayLine bypassDelayL_, bypassDelayR_;
    juce::AudioBuffer<float> bypassDry_;
    float bypassMix_ = 0.0f;
    float bypassStep_ = 0.0f;
    bool  hasRenderedActive_ = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(DrumAudioProcessor)
};
