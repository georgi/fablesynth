// The SQ-4 conductor (docs/sq4-clips.md §9) — C++ port of src/seq/store.ts
// (owner/queue launcher state, quantize boundary scheduling against the
// shared context-frame timebase, and the track gain (fader x mute x solo)
// math), minus React/zustand/persistence. JUCE-free.
//
// Devices execute stamped commands and report back; owner flips on their
// clipstart/clipstop acks so the UI shows what is audible. The web rig
// carries a 250 ms watchdog to cope with dropped WebAudio port messages;
// this port has none — acks travel an in-process FIFO (Task 8's
// SeqProcessor) sized so they cannot be dropped.
//
// DIVERGENCE from docs/sq4-clips.md §6 ("acks carry no identity"): here a
// Start ack carries the launch identity (scene index) of the clip that
// actually swapped in at the device, and onClipStart flips the owner to THAT
// scene rather than to whatever was scheduled most recently. The web can rely
// on acks carrying no identity because its ack turnaround is a microtask; this
// port's ack turnaround is a real ~33 ms drain-timer window, long enough for a
// second clip to be queued between a clip starting and its ack landing. Without
// the identity, that second clip's scene would be promoted to owner while the
// first is still the audible one (Finding 1). The identity closes it: the ack
// names its own clip, and the queue is cleared only when it matches.
#pragma once

#include "SeqModel.h"
#include "SeqProtocol.h"
#include "ClipLibrary.h"
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace fable {

// The conductor's outbound side — implemented by SeqProcessor (Task 8) as a
// FIFO into the audio thread, and by tests as a recording fake.
struct ConductorIO {
    virtual double now() = 0;                                                     // current shared frame
    virtual void ioScheduleClip(int t, const std::vector<uint8_t>& bytes, int bars, double atFrame, int tag) = 0;
    virtual void ioScheduleStop(int t, double atFrame) = 0;
    virtual void ioUpdateClip(int t, const std::vector<uint8_t>& bytes, int bars) = 0;
    virtual void ioScheduleArpClip(int t, const ClipData& c, double at, int tag) { ioScheduleClip(t, c.bytes, c.bars, at, tag); }
    virtual void ioUpdateArpClip(int t, const ClipData& c) { ioUpdateClip(t, c.bytes, c.bars); }
    virtual void ioSetTrackGain(int t, float gain, bool open) = 0;               // post-curve plus logical gate
    virtual void ioSendTempo(double bpm, double swing, double anchorFrame) = 0;
    virtual ~ConductorIO() = default;
};

class Conductor {
public:
    Conductor(SessionData session, ConductorIO& io, double sampleRate);

    void powerOn();                       // initialise tempo/gains; transport stays stopped
    void reprepare(double sampleRate);    // re-apply tempo/gains/active clips after SR/block change without losing live state
    void syncHostTempo(double bpm, double anchor); // follow DAW host tempo while preserving live playback
    void startTransport();                // re-anchor at now()+256 and roll the clock
    void stopTransport();                 // immediate stop for every owned/queued track

    // UI actions (message thread only):
    void launch(int t, int s);
    void stopTrack(int t);
    void launchScene(int s);
    void stopScene(int s);
    void stopAll();
    void togglePassThrough(int s, int t);
    bool updateDrumClip(int scene, const ClipData&);
    void updateClipBytes(int s, int t, std::vector<uint8_t> bytes, int bars);
    bool updateClipAutomation(int s, int t, const std::vector<AutoLane>& lanes);
    // Melodic POLY (web store updateClipBytes' sequenceRhythm): once a clip has
    // a rhythm it keeps one; a default rhythm on a clip that never had POLY
    // stays absent. Rejected for DR-1 tracks and invalid settings.
    bool updateClipRhythm(int s, int t, const SequenceRhythm& rhythm);
    void updateClipArp(int s, int t, const ArpSettings&);
    // Linked chord-track clips in scene s other than track t (web linkedClipTracks).
    std::vector<int> linkedChordTracks(int s, int t) const;
    // Tracks whose clip in scene s follows the scene progression (web sceneChordTracks).
    std::vector<int> sceneChordTracks(int s) const { return linkedChordTracks(s, -1); }
    // Gives every linked clip of scene s the progression (web sceneChordWrites)
    // through updateClipArp, so live clips hot-swap. False when none is linked.
    bool setSceneChords(int s, const std::array<ArpChord, kMaxArpChords>& chords, int count, int key, int bars);
    void createClip(int s, int t);
    // Replace or create exactly one scene cell from a compatible library
    // entry. A live/pending target is updated in place (phase preserved).
    // Note clips are transposed and octave-folded into the packed format's
    // -12..+23 range.
    // Returns false without changing the session when validation,
    // compatibility, bounds, or transposition fails.
    bool loadLibraryClip(int s, int t, const ClipLibraryEntry& entry,
                         int transposeSemitones = 0);
    // Editing verbs (editing-concept: selection -> verbs -> transport). All
    // follow the same mutate-then-emit pattern as loadLibraryClip and return
    // false without changing the session when the target is invalid.
    // deleteClip: clear a filled cell; if the track owns or queues that cell,
    // an immediate stop is emitted first (the clip no longer exists, so there
    // is nothing musical to wait for).
    bool deleteClip(int s, int t);
    // pasteClip: replace or create one cell from clipboard data. The machine-
    // compat gate is the same byte-length check validateSession enforces:
    // bytes.size() must equal bars * sqBytesPerBar(track machine). Overwrite
    // is allowed; a live/pending target is hot-updated in place.
    bool pasteClip(int s, int t, const ClipData& clip);
    // moveClip: move (or with copy=true, duplicate) a filled cell to another
    // cell. Rejected across different machines and onto itself.
    bool moveClip(int fromS, int fromT, int toS, int toT, bool copy);
    void setTrackPatch(int t, PatchRef patch);
    void toggleSceneMute(int s);
    void toggleTrackMute(int t);
    void toggleSolo(int t);
    void cycleQuant(int d);
    void setTrackVol(int t, float v);
    void setSwing(double v);
    bool setBpm(double bpm);              // guarded: only while no track owned/queued; re-anchors

    // audio-thread acks, delivered on the message thread by the editor timer.
    // `scene` is the launch identity the device stamped on the Start ack (the
    // scene whose clip actually started) — the owner flips to it, and the queue
    // clears only when it still names that scene (see the header divergence).
    void onClipStart(int t, int scene);
    void onClipStop(int t);

    // views for the UI:
    const SessionData& session() const { return session_; }
    // Message-thread document edits only; transport, acks and meters do not change it.
    // Clip/scene/session content only; fader moves are tracked by mixRevision().
    std::uint64_t documentRevision() const { return documentRevision_; }
    std::uint64_t mixRevision() const { return mixRevision_; }
    std::uint64_t editRevision() const { return documentRevision_ + mixRevision_; }
    int ownerOf(int t) const;    // -2 = none
    int queueOf(int t) const;    // -2 = none, SQ_STOP = stop queued
    bool sceneMuted(int s) const;
    bool trackMuted(int t) const;
    bool soloed(int t) const;
    // Port of model.ts isTrackAudible (docs/sq4-clips.md): a track is audible
    // only when owned AND not muted/soloed-out AND its owning scene isn't
    // muted -- the single gate the UI (scene dots, cell MUTED state, footer
    // NOW label) should read instead of checking ownerOf/sceneMuted alone.
    bool trackAudible(int t) const { return isTrackAudible(t, owner_, trackMute_, sceneMute_, solo_); }
    Quant quant() const { return quant_; }
    double swing() const { return swing_; }
    float trackVol(int t) const;
    bool playing() const { return playing_; }
    double anchor() const { return anchor_; }
    SqSongPos songPos() const;   // derived from io.now()

    static float gainCurve(float v) { return v * v * 1.4f; }

private:
    double boundary() const;
    void applyGains();

    SessionData session_;
    std::uint64_t documentRevision_ = 0, mixRevision_ = 0;
    std::unordered_map<int, int> owner_, queue_;
    std::vector<bool> sceneMute_, trackMute_, solo_;
    Quant quant_;
    std::vector<float> trackVol_;
    double swing_ = 0, anchor_ = 0;
    bool playing_ = false;
    ConductorIO& io_;
    double sr_;
};

} // namespace fable
