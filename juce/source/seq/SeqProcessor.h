#pragma once

#include "../agent/FableAgent.h"

#include <juce_audio_processors/juce_audio_processors.h>

#include "AudioRecorder.h"
#include "dsp/Conductor.h"
#include "dsp/ClipLibrary.h"
#include "dsp/MasterBus.h"
#include "dsp/SeqModel.h"
#include "dsp/SnapshotHistory.h"
#include "../dsp/Engine.h"
#include "../dsp/AutomationTelemetry.h"
#include "../dsp/Fx.h"
#include "../dsp/ParametricEq.h"
#include "../dsp/ClipHost.h"   // fable::HostEvent
#include "../bass/dsp/BassEngine.h"
#include "../bass/dsp/BassFx.h"
#include "../drum/dsp/DrumEngine.h"

#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <map>
#include <unordered_map>
#include <vector>

namespace fable {
// SQ-4's flat host-parameter table (master/swing/bpm/quant/vol0..3), pid
// strings "master" … "vol3" — the fui control resolver installed by
// SeqHeader.cpp (same pattern as bassParamInfo/drumParamInfo).
const std::vector<ParamInfo>& seqParamInfo();
// Session-bus-only controls. Their UI-facing ids deliberately omit the
// `master.` storage prefix so the shared FX modules can address `fx.*`.
const std::vector<ParamInfo>& masterFxParamInfo();
} // namespace fable
// FableSynth SQ-4 (session launcher) processor. Hosts all four FableSynth
// engines — DR-1 (DrumEngine), BL-1 (BassEngine), and two WT-1 (Engine) — in a
// single plugin and renders them under one shared frame timebase, driven by the
// message-thread Conductor (owner/queue launcher, quantize scheduling, mute/
// solo gain math). v1 assumes the factory 4-track layout {DR1, BL1, WT1, WT1}.
//
// Threading (mirrors the standalone processors' lock-free scheme):
//  - The Conductor lives on the message thread. Its ConductorIO turns each
//    musical decision into a Cmd pushed through cmdFifo_ (juce::AbstractFifo,
//    256 slots), drained at the top of processBlock and applied to the engines.
//  - Clip bytes travel as std::shared_ptr<std::vector<uint8_t>> built on the
//    message thread — no audio-thread allocation *in Task 8's command scheme*
//    (the Cmd/Ack FIFOs and their payload handoff). Nor inside the engines:
//    ClipHost::prepare() (called from setHostClipMode(true) in prepareToPlay)
//    reserves the clip byte buffers and the event buffer, and the
//    pending->playing handoff is a capacity-preserving std::swap, so
//    scheduleClip/updateClip/tick and events.push_back() are all allocation-
//    free in steady state after prepare. The audio thread reads the
//    slot's shared_ptr in place (hostClip/hostClipUpdate *copy* the bytes into
//    the engine's ClipHost) and never resets it. The shared_ptr is recycled
//    only when the message thread overwrites that slot on a later push, so the
//    only free() ever happens on the message thread (see cmdSlots_ note below).
//  - Acks (clipstart/clipstop) flow back through ackFifo_ (512); drainAcks()
//    pops them into Conductor::onClipStart/Stop and polls the musical APVTS
//    params (swing/bpm/vol0..3) into the conductor. The processor itself owns
//    this pump via a private juce::Timer (30 Hz, started in prepareToPlay,
//    stopped in releaseResources/destructor) so acks and param changes are
//    delivered even headless (offline bounce, no editor open); the editor and
//    tests may still call drainAcks() directly — it's idempotent, and every
//    caller runs on the message thread, so concurrent/double drains are safe.
//    Step/bar positions are written straight to atomics on the audio thread.
class SeqAudioProcessor : public juce::AudioProcessor, private juce::Timer {
public:
    SeqAudioProcessor();
    ~SeqAudioProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override { stopTimer(); agentOutputMeter_.reset(); }
    void reset() override;
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlockBypassed(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "FableSynth SQ-4"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override;

    int getNumPrograms() override;
    int getCurrentProgram() override;
    void setCurrentProgram(int) override;
    const juce::String getProgramName(int) override;
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    // Session import/export (web-compatible SessionDoc v:1 JSON — see
    // SessionCodec.h). LOAD/SAVE (SeqHeader) and setStateInformation's session
    // child both funnel through these so there is one rebuild-the-conductor
    // path. applySessionJson stops all tracks first, then rebuilds the
    // conductor from the decoded doc (same sequencing as the old
    // setStateInformation logic); returns false (session unchanged) if the
    // JSON fails validation.
    bool applySessionJson(const juce::String& json);
    juce::String currentSessionJson() const;
    /** currentSessionJson() plus the live master section, for SAVE. */
    juce::String exportSessionJson() const;
    juce::RangedAudioParameter* masterFxParameter(const juce::String& uiId) const;
    fable::FxTelemetry masterFxTelemetry() const;
    std::array<float, 3> masterLimiterTelemetry() const;

    // ---- analysis taps (message thread; lock-free, see dsp/AnalysisTap.h) ----
    // Stereo sample streams for FFT/RMS analysis (ASSIST, auto-EQ):
    //  trackTap(t)       track t after alignment, fader, mute and solo
    //  masterInputTap()  the sum of those tracks, before master FX and gain
    //  masterOutputTap() the final output after master FX, gain and limiters
    const fable::ProgramTap& trackTap(int t) const { return taps_->track[(size_t)juce::jlimit(0, kTracks - 1, t)]; }
    const fable::ProgramTap& masterInputTap() const { return taps_->masterIn; }
    const fable::ProgramTap& masterOutputTap() const { return taps_->masterOut; }
    // COMP detector traces (auto-comp). track -1 is the master compressor;
    // track 0 (DR-1) takes pad >= 0 for a pad strip, else the group strip.
    const fable::DetectorTrace& compTrace(int track, int pad = -1) const;
    // DR-1 KIT MIX capture of the hosted drum track (DrumEngine::padCapture).
    void setDrumPadCapture(bool on) { drum_.setPadCapture(on); }
    const fable::PadCaptureTap& drumPadCapture(int pad) const { return drum_.padCapture(pad); }

    // ---- editing undo substrate (message thread) -----------------------------
    // Bounded (50) session-JSON snapshot stack over currentSessionJson()/
    // applySessionJson (editing-concept: undo covers editing verbs only).
    // Callers push exactly ONE snapshot per gesture, BEFORE mutating (a
    // continuous drag coalesces to one entry). undo()/redo() restore via the
    // same rebuild-the-conductor path as applySessionJson — a coarse restore
    // that stops all tracks is accepted for v1 — but do NOT clear the history;
    // external loads (applySessionJson: LOAD button, setStateInformation,
    // applySessionPreset) DO clear it, because those snapshots would restore a
    // different document.
    void pushUndoSnapshot() { history_.push(currentSessionJson()); }
    bool undo();
    bool redo();
    void clearHistory() { history_.clear(); }
    bool canUndo() const { return history_.canUndo(); }
    bool canRedo() const { return history_.canRedo(); }

    // ---- SQ-4 surface --------------------------------------------------------
    // The conductor half (message thread). Valid after prepareToPlay().
    fable::Conductor& conductor() { return *conductor_; }

    // Editor timer (~30 Hz) / tests call this to deliver the audio thread's
    // clipstart/clipstop acks to the conductor and reset stopped step readouts.
    void drainAcks();
    fable::FxTelemetry fxTelemetry(int track, int pad = 0, int bus = 0) const {
        if (track == 0) return drum_.fxTelemetry(pad, bus);
        if (track == 1) return bassFx_.telemetry();
        return wtFx_[(size_t)juce::jlimit(0, 1, track - 2)].telemetry();
    }

    // Re-apply a track's PatchRef (message thread) via the command FIFO — the
    // patch stepper (Task 11) uses this to hot-swap a track's sound.
    void applyTrackPatch(int t);

    // Hosted native-device bridge (message thread). Parameter edits update the
    // session PatchRef first, then cross to the audio thread through Cmd::Patch.
    std::unordered_map<std::string, float> trackParameterValues(int t) const;
    void setTrackInlineParams(int t, const std::unordered_map<std::string, float>& values);
    void setTrackFactoryPatch(int t, int program);
    int trackFactoryProgram(int t) const;
    // Preset browser (message thread): the track's whole session patch, written back
    // exactly (factory index, or inline params over a factory base), and the flat
    // engine parameter values a patch resolves to.
    fable::PatchRef trackPatch(int t) const;
    void setTrackPatchRef(int t, fable::PatchRef patch);
    std::vector<float> patchParamValues(int t, const fable::PatchRef& patch) const;
    // Parameter ids and names of a track's device, in the order patchParamValues() uses.
    const std::vector<fable::ParamInfo>& trackParamCatalog(int t) const;

    // Top-level factory library: each program is a complete SQ-4 session,
    // including clips, device patches, tempo, quantize, and mixer state.
    int currentSessionPreset() const;
    // Message-thread serialized-document generation, independent of playback.
    std::uint64_t sessionEditRevision() const;    // content + mixer (preset matching, dirty tracking)
    std::uint64_t sessionContentRevision() const; // excludes fader moves (scene grid caches)
    void applySessionPreset(int index);

    // Clip-library load boundary used by the future browser. Both variants
    // preserve the track patch and replace/create only (scene, track).
    bool loadClipLibraryEntry(int scene, int track,
                              const fable::ClipLibraryEntry& entry,
                              int transposeSemitones = 0);
    bool loadFactoryClip(int scene, int track, int libraryIndex,
                         int transposeSemitones = 0);

    int deviceNumTables(int t) const;
    const fable::GeneratedTable* deviceTableAt(int t, int index) const;
    juce::String deviceTableName(int t, int index) const;

    void auditionDrum(int pad, float velocity);
    void selectDrumPad(int pad);
    void auditionBassOn(int semitone, float velocity);
    void auditionBassOff(int semitone);
    void auditionWtOn(int track, int note, float velocity);
    void auditionWtOff(int track, int note);

    uint32_t consumeDrumHitFlags() { return drumHitFlags_.exchange(0, std::memory_order_relaxed); }
    int drumLanePosition(int pad) const { return pad >= 0 && pad < 16 ? drumLanePositions_[(size_t)pad].load(std::memory_order_relaxed) - 1 : -1; }
    float drumVizPosition(int oscillator) const;
    float liveDrumFilter(const juce::String& id) const {
        const int pid=fable::drumIdFromString(id.toStdString());
        if (pid<0 || pid>=fable::DG_SEQ_BPM) return std::numeric_limits<float>::quiet_NaN();
        const int pad=pid/fable::DPAD_NFIELDS, field=pid%fable::DPAD_NFIELDS;
        const float cut=liveDrumFilter_[(size_t)pad][0].load(std::memory_order_relaxed);
        if (cut<=0) return std::numeric_limits<float>::quiet_NaN();
        return field==fable::DP_FLT_CUT ? cut : field==fable::DP_FLT_RES
            ? liveDrumFilter_[(size_t)pad][1].load(std::memory_order_relaxed) : std::numeric_limits<float>::quiet_NaN();
    }
    float drumVizEnvelope() const { return drumVizEnv_.load(std::memory_order_relaxed); }
    float bassVizPosition() const { return bassVizPos_.load(std::memory_order_relaxed); }
    float bassVizCutoff() const { return bassVizCut_.load(std::memory_order_relaxed); }
    int bassCurrentSemitone() const { return bassVizSemi_.load(std::memory_order_relaxed); }
    float wtVizPosition(int track, int oscillator) const;
    int wtVoiceCount(int track) const;
    // Live route sum for a WT track's MOD_DESTS index; NaN while idle so the
    // hosted knob live dots hide (same contract as FableAudioProcessor).
    float wtLiveFilterCut(int track, const juce::String& id) const;
    float wtLiveMod(int track, int dest) const;
    float liveAutomation(int track,const juce::String& id) const;
    double preparedSampleRate() const { return preparedSampleRate_; }

    // Test hook: snapshot of a track's live audio-thread param array. Used to
    // verify a patch swap (applyTrackPatch) actually reached the engine and
    // not just the session doc — call after draining the Cmd FIFO (any
    // processBlock).
    std::vector<float> debugTrackParams(int t);

    // Published by the audio thread. currentFrame is the shared timebase read by
    // ConductorIO::now(): frames elapsed = the frame index the *next* block will
    // render from, so a launch issued between blocks and the block that consumes
    // it agree on the frame (see processBlock).
    static_assert(std::atomic<float>::is_always_lock_free, "audio-thread atomic<float> must be lock-free");
    static_assert(std::atomic<double>::is_always_lock_free, "audio-thread atomic<double> must be lock-free");
    static_assert(std::atomic<int>::is_always_lock_free, "audio-thread atomic<int> must be lock-free");
    static_assert(std::atomic<uint32_t>::is_always_lock_free, "audio-thread atomic<uint32_t> must be lock-free");
    static_assert(std::atomic<bool>::is_always_lock_free, "audio-thread atomic<bool> must be lock-free");
    std::atomic<double> currentFrame { 0 };
    std::atomic<int>    trackStep[4];   // -1 = no position (stopped)
    std::atomic<int>    trackBar[4];
    std::atomic<float>  trackRms[4];    // post-gain running RMS, for the VU

    // Copy the most recent n post-limiter mono samples (oldest -> newest).
    float readScope(float* dest, int n) const;

    // ---- live master audio recording (24-bit stereo WAV, RT-safe) -----------
    bool startRecording(const juce::File& targetFile);
    bool startTempRecording();
    fable::seq::AudioRecorder::Result stopRecording();
    bool isRecording() const noexcept { return recorder_ && recorder_->isRecording(); }
    double recordedSeconds() const noexcept { return recorder_ ? recorder_->recordedSeconds() : 0.0; }
    std::uint64_t recordedFrames() const noexcept { return recorder_ ? recorder_->recordedFrames() : 0; }
    juce::String suggestedRecordingFilename() const;

    fable::FableAgent& getAgent();
    std::uint64_t getAgentEditRevision() const { return agentEditRevision_; }
    std::uint64_t trackPatchRevision(int track) const {
        return track >= 0 && track < 4 ? trackPatchRevision_[(size_t)track].load() : 0;
    }
    juce::AudioProcessorValueTreeState apvts;

private:
    friend struct SeqOutputTestAccess;
    friend struct SeqSessionCacheTestAccess;
    // Host program queries may overlap UI polling. This lock protects only
    // reader memoization; SessionData edits retain their existing message-thread
    // contract and must not run concurrently with document reads. No DSP lock.
    mutable juce::CriticalSection sessionPresetCacheLock_;
    std::uint64_t sessionEpoch_ = 0; // guarded by sessionPresetCacheLock_
    void bumpSessionEpoch();         // call AFTER the session/conductor swap
    mutable std::uint64_t observedSessionEpoch_ = 0, observedDocumentRevision_ = 0;
    mutable std::uint64_t sessionEditRevision_ = 0;
    mutable std::uint64_t observedContentEpoch_ = 0, observedContentRevision_ = 0, sessionContentRevision_ = 0;
    mutable std::uint64_t cachedPresetRevision_ = 0, presetMatchEvaluations_ = 0;
    mutable bool presetMatchValid_ = false;
    mutable int cachedSessionPreset_ = -1;
    std::array<std::atomic<std::uint64_t>, 4> trackPatchRevision_ {};
    std::uint64_t agentEditRevision_ = 0;
    fable::AudioMeter agentOutputMeter_;
    std::unique_ptr<fable::FableAgent> agent_;
    std::atomic<std::uint64_t> agentStateGeneration_ { 0 };
    static constexpr int kTracks = 4;

    juce::AudioProcessorValueTreeState::ParameterLayout createLayout();

    // ---- command FIFO (message thread -> audio thread) ----------------------
    struct Cmd {
        enum class K { Clip, Stop, Update, Gain, Tempo, Patch, Reset,
                       DrumTrigger, DrumSelect, BassOn, BassOff, WtOn, WtOff } k = K::Gain;
        int t = 0, bars = 0, tag = 0, key = 0;       // tag = launch scene (Clip)
        double at = 0, bpm = 0, swing = 0, anchor = 0;
        float gain = 0;
        bool open = false;                         // logical track gate, independent of fader
        uint32_t gen = 0;                            // Reset: the new generation
        std::shared_ptr<std::vector<uint8_t>> bytes; // Clip / Update
        fable::ArpPattern arp;
        fable::SequenceRhythm rhythm;
        fable::ScaleMap scale; // SEQ-mode clips: written-note scale map (Scales.h)
        std::shared_ptr<const fable::AutoBank> autoBank;
        std::shared_ptr<fable::DrumRhythm> drumRhythm;
        std::shared_ptr<std::vector<float>>  params; // Patch (flat engine params)
    };
    void pushCmd(Cmd&& c);
    void drainCmds();

    // ConductorIO: every method builds a Cmd on the message thread and pushes it.
    struct IO : fable::ConductorIO {
        explicit IO(SeqAudioProcessor& o) : p(o) {}
        double now() override { return p.currentFrame.load(std::memory_order_relaxed); }
        void ioScheduleClip(int t, const std::vector<uint8_t>& bytes, int bars, double at, int tag) override;
        void ioScheduleStop(int t, double at) override;
        void ioUpdateClip(int t, const std::vector<uint8_t>& bytes, int bars) override;
        void ioScheduleArpClip(int t, const fable::ClipData&, double at, int tag) override;
        void ioUpdateArpClip(int t, const fable::ClipData&) override;
        void ioSetTrackGain(int t, float gain, bool open) override;
        void ioSendTempo(double bpm, double swing, double anchor) override;
        SeqAudioProcessor& p;
    };
    IO io_ { *this };

    // ---- ack FIFO (audio thread -> message thread) --------------------------
    // Each ack carries the command generation live when the audio thread pushed
    // it (see cmdGen_); drainAcks drops any whose generation no longer matches.
    struct Ack { int t = 0; fable::HostEvent ev {}; uint32_t gen = 0; };
    void pushAck(int t, const fable::HostEvent& ev, uint32_t gen);

    // Generation tag that invalidates acks stamped before a conductor swap.
    // Two copies deliberately, one per thread:
    //  - cmdGen_ (atomic) is the MESSAGE-thread reference. applySessionJson
    //    bumps it, then pushes a K::Reset command carrying the new value, then
    //    the four stops + rebuild. drainAcks (message thread) drops any ack
    //    whose gen != cmdGen_.
    //  - audioGen_ (plain, audio-thread-owned) is what the audio thread STAMPS
    //    on every ack. It only changes when a K::Reset command drains, i.e. in
    //    FIFO order relative to the stops that follow it.
    // Why not stamp acks directly from cmdGen_? Because reading the atomic after
    // drainCmds races the message thread: applySessionJson could bump it in the
    // gap between drainCmds and the load, so an event generated by the OLD
    // session this block would be stamped with the NEW gen and wrongly survive
    // the drainAcks filter. Advancing audioGen_ only through the ordered Reset
    // command removes the race: an event produced before the Reset drains
    // carries the old gen (dropped); after the Reset drains, the only events
    // that can be produced are Stop acks, because the Reset is FIFO-ordered
    // ahead of the four stops and those stops disarm every pending clip before
    // any Start could fire — so no false owner can ever reach the new conductor.
    std::atomic<uint32_t> cmdGen_ { 0 };
    uint32_t audioGen_ = 0; // audio-thread copy, advanced only by a K::Reset cmd

    // ---- per-track render helpers (audio thread) ----------------------------
    void renderDrum(float* L, float* R, int n);
    void renderBass(float* L, float* R, int n);
    void renderWt(int i, float* L, float* R, int n);
    int  takeEvents(int t, fable::HostEvent* out, int max);

    // ---- patch application --------------------------------------------------
    std::vector<float> computeTrackParams(int t, const fable::PatchRef& patch) const;
    void loadTrackParams(int t, const std::vector<float>& v); // audio thread

    // ---- session param polling (message thread) -----------------------------
    void pollSessionParams();

    // APVTS raw values are atomic, so processBlock snapshots the musical
    // surface once and applies it on the audio thread. The timer still mirrors
    // changes into the editable session document, but sound no longer waits
    // for a message-loop turn during offline/headless rendering.
    struct MusicalParams {
        float master = 0.75f, swing = 0.0f, bpm = 122.0f;
        std::array<float, kTracks> vol {{ 0.75f, 0.75f, 0.75f, 0.75f }};
    };
    MusicalParams snapshotMusicalParams() const;
    void applyMusicalParams(const MusicalParams& values);

    // applySessionJson minus the history clear — the shared restore path used
    // by external loads AND by undo/redo (which must keep their stacks).
    // `withMaster` restores a stored master section; undo/redo leave it alone.
    bool restoreSessionJson(const juce::String& json, bool withMaster = false);

    // juce::Timer: the processor's own 30 Hz pump for drainAcks() (see the
    // threading note above) — private since only the processor drives it.
    void timerCallback() override { drainAcks(); }

    // The four engines + their standalone FX chains (identical topology/order).
    std::array<std::atomic<int>, 16> drumLanePositions_{};
    fable::DrumEngine drum_;
    fable::BassEngine bass_;  fable::BassFx bassFx_;
    fable::Engine     wt_[2]; fable::Fx     wtFx_[2];

    std::vector<fable::TablePtr> wtTables_, drumTables_, bassTables_;

    std::unique_ptr<fable::Conductor> conductor_;
    // Seed only — the constructor (factory session) and applySessionJson
    // (restored doc — also setStateInformation's SESSION path, which funnels
    // through applySessionJson) write it, then immediately hand it to a
    // freshly built Conductor. Once conductor_ exists, IT is the runtime
    // truth (patch swaps, mute/solo, vol, ...); anything on a live/runtime
    // path must read
    // conductor_->session(), never this member, or it'll act on a stale copy
    // (see applyTrackPatch's history — it did exactly that).
    fable::SessionData initialSession_;

    // Editing-verb undo history (see the public undo API above).
    fable::SnapshotHistory<juce::String> history_ { 50 };

    // Sample rate from the most recent prepareToPlay() call. applySessionJson
    // uses this (not getSampleRate()) to decide whether it's safe to rebuild
    // the conductor/engines: JUCE's getSampleRate() only reflects a value a
    // host wrapper pushed via setRateAndBufferSizeDetails, which plugin-
    // boundary tests that call prepareToPlay() directly never do — this
    // member tracks the same fact from the value we actually receive.
    double preparedSampleRate_ = 0.0;

    // NB: cmdSlots_ holds the shared_ptr for a consumed command until the
    // message thread overwrites that slot on its next wrap of the FIFO — that
    // overwrite is where the byte vector is freed, always off the audio thread.
    juce::AbstractFifo cmdFifo_ { 256 };
    // Heap-held, allocated once at construction: a Cmd carries an ArpPattern
    // (~2.8 KB), so 256 inline slots made the processor ~1.5 MB, too large for
    // stack instances in tests and tool code.
    std::unique_ptr<std::array<Cmd, 256>> cmdSlotStore_ = std::make_unique<std::array<Cmd, 256>>();
    std::array<Cmd, 256>& cmdSlots_ = *cmdSlotStore_;
    static constexpr int kAckFifoSize = 4096;
    juce::AbstractFifo ackFifo_ { kAckFifoSize };
    std::unique_ptr<std::array<Ack, kAckFifoSize>> ackSlotStore_ = std::make_unique<std::array<Ack, kAckFifoSize>>();
    std::array<Ack, kAckFifoSize>& ackSlots_ = *ackSlotStore_;

    double frame_ = 0;
    juce::SmoothedValue<float> trackGain_[4]; // ~15 ms ramps
    std::atomic<float>* rawMaster_ = nullptr;
    std::array<std::atomic<float>*, fable::MASTER_FX_PARAMS> rawMasterFx_ {};

    // Pure Zone 1 master bus (dsp/MasterBus.h); thin aliases preserve friend
    // test access (SeqOutputTestAccess) without duplicating DSP state.
    using Limiter = fable::seq::MasterBus::LegacyLimiter;
    fable::seq::MasterBus masterBus_;
    fable::seq::MasterBus::MasterFx& masterFx_ = masterBus_.fx;
    fable::seq::MasterBus::LegacyLimiter& limiter_ = masterBus_.limiter;
    fable::LookaheadLimiter& outputLimiter_ = masterBus_.outputLimiter;
    fable::seq::MasterBus::GainSmoother& masterGain_ = masterBus_.masterGain;

    void processMaster(float* l, float* r, int n, const float* key = nullptr) noexcept {
        masterBus_.process(l, r, n, key);
    }

    // COMP side-chain key bus (src/seq/rig.ts wireKeyBus): channels 0-3 are
    // the post-fader tracks, 4 the DR-1 kick (pad 01 dry, after the drum
    // fader), each mono (L + R) / 2. The master reads it aligned with the
    // mix. Devices read it exactly kKeyDelay samples late, as the web rig's
    // one-quantum delay does; processBlock renders in chunks of at most
    // kKeyDelay while a device key is in use so that frame is always written.
    static constexpr int kKeyDelay = 128;
    static constexpr int kKeyRing = 512; // power of two > kKeyDelay + chunk
    std::array<std::array<float, kKeyRing>, fable::KEY_CHANNELS> keyRing_ {};
    uint64_t keyFrame_ = 0; // frames written to keyRing_
    std::array<std::array<float, kKeyDelay>, fable::KEY_CHANNELS> deviceKey_ {};
    juce::AudioBuffer<float> keyBus_; // this chunk's key bus, sized in prepareToPlay
    bool deviceKeys_ = false;          // this chunk renders with device keys
    void readDeviceKeys(int n);
    const float* deviceKey(int channel) const {
        return deviceKeys_ && channel >= 0 ? deviceKey_[(size_t)channel].data() : nullptr;
    }

    // Heap-held analysis taps (about 1.5 MB), allocated with the processor.
    struct Taps {
        std::array<fable::ProgramTap, kTracks> track;
        fable::ProgramTap masterIn, masterOut;
    };
    std::unique_ptr<Taps> taps_ = std::make_unique<Taps>();
    std::unique_ptr<fable::seq::AudioRecorder> recorder_ = std::make_unique<fable::seq::AudioRecorder>();
    bool recordingIsTemp_ = false;

    void alignTrack(int track, float* l, float* r, int n);
    std::array<std::array<fable::DelayLine, 2>, kTracks> trackDelay_;
    std::array<int, kTracks> trackDelaySamples_ {};
    // Aligns pre-pad-FX dry kick key to the latency-compensated drum mix.
    fable::DelayLine kickKeyDelay_;
    int kickKeyDelaySamples_ = 0;

    // Click-free, latency-preserving bypass delay + crossfade (~8 ms).
    std::array<fable::DelayLine, 2> bypassDelay_;
    fable::Smooth bypassWet_;
    float lastOutL_ = 0.0f, lastOutR_ = 0.0f;

    // Stereo summing precedes master processing even for a mono host layout.
    // All scratch/delay storage is sized only in prepareToPlay.
    juce::AudioBuffer<float> masterBuf_; // 2 ch
    juce::AudioBuffer<float> trackBuf_; // 2 ch
    juce::AudioBuffer<float> drumAux_;  // 8 ch (AUX 1..4)

    static constexpr int kScopeSize = 2048;
    std::array<std::atomic<float>, kScopeSize> scopeRing_ {};
    std::atomic<int> scopeWrite_ { 0 };

    // Audio-thread visual state published atomically for hosted device views.
    std::atomic<uint32_t> drumHitFlags_ { 0 };
    std::array<std::array<std::atomic<float>,2>,fable::DR_NPADS> liveDrumFilter_{};
    std::atomic<float> drumVizA_ { -1 }, drumVizB_ { -1 }, drumVizEnv_ { 0 };
    std::atomic<float> bassVizPos_ { -1 }, bassVizCut_ { -1 };
    std::atomic<int> bassVizSemi_ { -100 };
    std::atomic<float> wtVizA_[2] {{ -1 }, { -1 }}, wtVizB_[2] {{ -1 }, { -1 }};
    std::atomic<int> wtVoices_[2] {{ 0 }, { 0 }};
    std::array<std::array<std::atomic<float>, fable::NUM_MOD_DESTS>, 2> wtLiveMod_{};
    fable::AutomationTelemetry<fable::DR_NUM_PARAMS> drumAutoTelemetry_;
    fable::AutomationTelemetry<fable::BL_NUM_PARAMS> bassAutoTelemetry_;
    std::array<fable::AutomationTelemetry<fable::NUM_PARAMS>,2> wtAutoTelemetry_;
    std::array<std::array<std::atomic<float>,2>,2> wtLiveFilterCut_{};
    std::atomic<bool> wtLiveModAny_[2] {{ false }, { false }};

    // cached raw params for the message-thread poll (swing / bpm / vol0..3).
    std::atomic<float>* rawSwing_ = nullptr;
    std::atomic<float>* rawBpm_ = nullptr;
    std::atomic<float>* rawVol_[4] {};
    float lastSwing_ = 0, lastBpm_ = 0, lastVol_[4] {};

    std::array<bool, kTracks> trackOpen_ {{ false, false, false, false }};
    bool audioTempoReady_ = false;
    double audioBpm_ = 122.0, audioSwing_ = 0.0, audioTempoAnchor_ = 0.0;

    // Optional DAW host AudioPlayHead sync (inactive in standalone / tests).
    std::atomic<bool> hostSynced_ { false };
    std::atomic<bool> hostPlaying_ { false };
    std::atomic<double> hostBpm_ { 0.0 };
    std::atomic<double> hostPpq_ { 0.0 };
    std::atomic<bool> hostHasPpq_ { false };
    bool lastHostPlaying_ = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SeqAudioProcessor)
};
