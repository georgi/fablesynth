#include "SeqFooterCacheChecks.h"
#include "SeqHeaderCacheChecks.h"
#include "VisualTimerChecks.h"
// SQ-4 plugin-boundary verification: instantiates the real SeqAudioProcessor
// and drives it the way a DAW + the editor timer would — the conductor
// (message thread) issues launches/stops/mutes, the audio thread renders and
// publishes acks, and drainAcks() bridges the two. Covers: silent-but-ticking
// idle, a scene launch that starts all four hosted engines on the shared bar
// grid, per-track mute, combined play/stop transport, stop decay, a full
// session+params state round-trip, and the web-compatible session JSON codec
// (SessionCodec.h), including cross-compat against a real web export
// (test/fixtures/web-session.json — regenerate with
// `npx tsx scripts/dump-session.ts > juce/test/fixtures/web-session.json`).
// Modeled on bass_host_test.cpp.
#include "../source/seq/SeqProcessor.h"
#include "../source/agent/AgentPanel.h"
#include "../source/seq/SeqEditor.h"
#include "../source/seq/SessionCodec.h"
#include "../source/seq/ClipLibraryStorage.h"
#include "../source/seq/dsp/SeqFactory.h"
#include "../source/seq/dsp/SeqProtocol.h"
#include "../source/seq/dsp/ClipLibrary.gen.h"
#include "../source/dsp/Presets.h"
#include "../source/ui/DeviceParameterBank.h"
#include "../source/ui/DeviceUiModel.h"
#include "../source/ui/WtUiModel.h"
#include "../source/drum/ui/DrumUiModel.h"
#include "../source/bass/ui/BassUiModel.h"
#include "../source/bass/dsp/BassParams.h"
#include "../source/bass/dsp/BassPatches.h"
#include "../source/drum/dsp/DrumKits.h"
#include "../source/drum/dsp/PatternLibrary.h"
#include "../source/drum/dsp/DrumPatches.h"
#include "../source/dsp/NoteSeq.h"
#include "../source/seq/ui/HostedDrumModel.h"
#include "../source/drum/DrumDeviceBody.h"
#include "../source/seq/ui/HostedBassModel.h"
#include "../source/seq/ui/HostedWtModel.h"
#include "../source/bass/ui/PitchSeqView.h"
#include "../source/ui/NoteSeqView.h"
#include "../source/ui/SequencePolyStrip.h"
#include "FxUiChecks.h"
#include "AutoMixSeqChecks.h"
#include "LeafControlCacheChecks.h"
#include "HiddenVisualPollingChecks.h"
#include "LabUiCacheChecks.h"
#include "TrackHeadsCacheChecks.h"
#include "SceneGridCacheChecks.h"
#include "SeqSessionCacheChecks.h"
#include "../source/ui/ArpPanel.h"
#include "../source/ui/Theme.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <vector>

static int failures = 0;
static void check(bool c, const char* msg, double val = 0) {
    std::printf("  [%s] %s (%.6g)\n", c ? "PASS" : "FAIL", msg, val);
    if (!c) failures++;
}

// Renders `blocks` blocks of 128 through the processor and returns the overall
// output RMS. Asserts every rendered sample is finite (check 3).
static double renderRms(SeqAudioProcessor& p, juce::AudioBuffer<float>& buf, int blocks) {
    double sumSq = 0;
    long cnt = 0;
    const int n = buf.getNumSamples();
    for (int b = 0; b < blocks; ++b) {
        buf.clear();
        juce::MidiBuffer midi;
        p.processBlock(buf, midi);
        for (int ch = 0; ch < buf.getNumChannels(); ++ch) {
            const float* d = buf.getReadPointer(ch);
            for (int i = 0; i < n; ++i) {
                if (!std::isfinite(d[i])) { failures++; }
                sumSq += (double)d[i] * d[i];
            }
        }
        cnt += (long)buf.getNumChannels() * n;
    }
    return std::sqrt(sumSq / (double)std::max(1L, cnt));
}

#include "../source/seq/DrumRhythmCodec.h"
#include "../source/ui/ArpCodec.h"
#include "render_session.h"
#include "AutomationHostChecks.h"
#include "AutomationUiChecks.h"
#include "SeqOutputChecks.h"

int main(int argc, char** argv) {
    juce::ScopedJuceInitialiser_GUI gui; // message manager for the processor

    if (argc >= 4 && juce::String(argv[1]) == "--render-preset")
        return renderSessionPreset(argv[2], juce::File(argv[3]), argc > 4 ? juce::String(argv[4]).getIntValue() : -1);

    if (argc >= 4 && juce::String(argv[1]) == "--render-session")
        return renderSessionFile(juce::File(argv[2]), juce::File(argv[3]));

    std::printf("\n== SQ-4 plugin-boundary test (SeqAudioProcessor) ==\n");
    check(checkVisualTimers(), "Shared visual clock rates, visibility, reparenting and lifetime");
    check(runLeafControlCacheChecks(), "Leaf cache refreshes changed parameters and rebuilt pad/FX controls");
    check(runHiddenVisualPollingChecks(), "Hidden visuals skip polling and refresh immediately on reveal");
    check(runLabUiCacheChecks(), "LAB cache preserves state, bypass, visibility, scale and animation speed");
    check(runSeqHeaderCacheChecks(), "Header clock changes preserve static cache and visible pixels");
    {
        auto footerProcessor = std::make_unique<SeqAudioProcessor>();
        footerProcessor->setCurrentProgram(40);
        footerProcessor->prepareToPlay(48000, 128);
        fui::SeqFooterView footer(*footerProcessor);
        check(checkSeqFooterCache(footer, *footerProcessor), "Footer static cache preserves live meters, state and scale");
    }
    check(runTrackHeadsCacheChecks(), "Track header cache refreshes visible state and scale");
    check(runSeqSessionCacheChecks(), "Session match cache invalidates on document edits only");
    {
        auto cacheProcessor = std::make_unique<SeqAudioProcessor>();
        cacheProcessor->setCurrentProgram(40);
        cacheProcessor->prepareToPlay(48000, 128);
        fui::SceneGridView cacheGrid(*cacheProcessor);
        check(checkSceneGridCache(cacheGrid, *cacheProcessor), "Scene cache preserves live overlays, edits and clip rejection");
    }
    SeqOutputTestAccess::run();
    testAutomationHost();
    testAutomationUi();
    failures += runSeqAutoMixChecks();

    // Hosted DR-1 folds all five processed buses into its one stereo track.
    // Routing a lone pad to AUX must match MAIN, including the group strip.
    {
        auto renderRoute = [](int bus, bool groupDrive) {
            SeqAudioProcessor hosted;
            hosted.prepareToPlay(48000, 128);
            auto params = fable::defaultDrumParams();
            params[fable::dpid(0, fable::DP_OUT)] = (float)bus;
            params[fable::dpid(0, fable::DP_OSCA_LEVEL)] = 0;
            params[fable::dpid(0, fable::DP_OSCB_LEVEL)] = 0.5f;
            params[fable::dpid(0, fable::DP_OSCB_TABLE)] = 0;
            params[fable::dpid(0, fable::DP_NOISE_LEVEL)] = 0;
            params[fable::dpid(0, fable::DP_FLT_ON)] = 0;
            for (int field : {fable::DP_FXCOMP_ON, fable::DP_FXCHORUS_ON,
                              fable::DP_FXDELAY_ON, fable::DP_FXREVERB_ON, fable::DP_FXDRIVE_ON}) {
                params[fable::dpid(0, field)] = 0;
                params[fable::dgfx(field)] = 0;
            }
            params[fable::dgfx(fable::DP_FXDRIVE_ON)] = groupDrive ? 1 : 0;
            params[fable::dgfx(fable::DP_FXDRIVE_AMT)] = 0.8f;
            params[fable::dgfx(fable::DP_FXDRIVE_MIX)] = 1;
            std::unordered_map<std::string, float> values;
            const auto& info = fable::drumParamInfo();
            for (size_t i = 0; i < params.size(); ++i) values[info[i].pid] = params[i];
            hosted.setTrackInlineParams(0, values);
            juce::AudioBuffer<float> buffer(2, 128);
            renderRms(hosted, buffer, 100); // settle all patch/gain smoothers
            hosted.auditionDrum(0, 1);
            std::vector<float> result;
            for (int b = 0; b < 64; ++b) {
                juce::MidiBuffer midi;
                hosted.processBlock(buffer, midi);
                result.insert(result.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + 128);
                result.insert(result.end(), buffer.getReadPointer(1), buffer.getReadPointer(1) + 128);
            }
            hosted.releaseResources();
            return result;
        };
        std::vector<float> clean;
        for (bool groupDrive : {false, true}) {
            const auto main = renderRoute(0, groupDrive);
            double energy = 0;
            for (float x : main) energy += x * x;
            check(energy > 0.001, "hosted routing reference is audible", energy);
            if (!groupDrive) clean = main;
            else {
                double change = 0;
                for (size_t i = 0; i < main.size(); ++i) change += std::abs(main[i] - clean[i]);
                check(change > 0.01, "hosted group drive changes the routed signal", change);
            }
            for (int bus = 1; bus < fable::DR_NBUSES; ++bus) {
                const auto aux = renderRoute(bus, groupDrive);
                double error = 0;
                bool finiteOutput = true;
                for (size_t i = 0; i < aux.size(); ++i) {
                    finiteOutput &= std::isfinite(aux[i]);
                    error = std::max(error, std::abs((double)aux[i] - main[i]));
                }
                check(finiteOutput && error < 1e-6,
                      groupDrive ? "processed AUX matches hosted MAIN" : "dry AUX matches hosted MAIN", error);
            }
        }
    }

    if (argc > 1 && juce::String(argv[1]) == "--drum-routing")
        return failures == 0 ? 0 : 1;

    // Native USER/IMPORTED persistence and portable .sqclip validation.
    {
        const auto root = juce::File("/private/tmp")
            .getChildFile("sq4-clip-library-test-" + juce::Uuid().toString());
        fable::ClipLibraryStorage storage(root);
        auto user = fable::factoryClipLibrary().front();
        user.id = "user-native-test"; user.name = "NATIVE USER TEST";
        juce::String error;
        check(storage.addUser(user, &error), "native USER clip persists", error.length());
        fable::ClipLibraryStorage restored(root);
        check(restored.users().size() == 1 && restored.users()[0].bytes == user.bytes,
              "native USER clip reloads from application storage");
        auto imported = fable::factoryClipLibrary()[1];
        imported.id = "imported-native-test"; imported.name = "NATIVE IMPORT TEST";
        check(restored.importSqclip(fable::ClipLibraryStorage::encodeSqclip({ imported }), &error),
              "validated .sqclip import persists as IMPORTED");
        fable::ClipLibraryStorage importedAgain(root);
        check(importedAgain.imported().size() == 1,
              "native IMPORTED clip reloads from application storage");
        auto malformed = fable::ClipLibraryStorage::encodeSqclip({ imported })
            .replace("\"bars\": 2", "\"bars\": \"2\"");
        check(!importedAgain.importSqclip(malformed, &error),
              "native .sqclip rejects coerced field types");
        auto explicitRoot = *std::find_if(fable::factoryClipLibrary().begin(),
                                          fable::factoryClipLibrary().end(),
                                          [](const auto& clip) { return clip.machine != fable::Machine::DR1; });
        explicitRoot.root = 0;
        explicitRoot.scale = "minor";
        explicitRoot.transpose = true;
        const auto withRoot = fable::ClipLibraryStorage::encodeSqclip({ explicitRoot });
        const auto sentinelRoot = withRoot.replace("\"root\": 0", "\"root\": -1");
        check(withRoot != sentinelRoot && !importedAgain.importSqclip(sentinelRoot, &error)
                  && error.contains("root out of range"),
              "native .sqclip rejects an explicit root sentinel");
        root.deleteRecursively();
    }

    // ---- Embedded fonts (Minimal skin): the shared Theme must serve Geist
    // display + Geist Mono, not the default-font stand-ins. ----
    check(fui::dispFont(10.0f).getTypefaceName().startsWith("Geist"), "dispFont is embedded Geist");
    check(fui::monoFont(10.0f).getTypefaceName().startsWith("Geist Mono"), "monoFont is embedded Geist Mono");
    check(fui::monoFont(10.0f, true).getTypefaceName().startsWith("Geist Mono"), "bold monoFont is embedded Geist Mono");
    check(fui::monoFontMedium(10.0f).getTypefaceName().startsWith("Geist Mono"), "monoFontMedium is embedded Geist Mono");
    check(fui::monoFont(10.0f).getHeight() > 12.0f, "monoFont sizes by em (point height)");
    check(fui::dispFont(10.0f).getHeight() > 12.0f, "dispFont sizes by em (point height)");

    // ---- shared hosted parameter backing ---------------------------------
    // A bank uses canonical descriptors, exposes the same parameter gestures
    // as APVTS-backed controls, and defers real work through its dirty flag.
    {
        const auto& catalog = fable::bassParamInfo();
        fui::DeviceParameterBank bank(catalog.data(), catalog.size());
        auto source = bank.source();
        auto* cutoff = source.parameter("flt.cut");
        check(cutoff != nullptr, "hosted parameter source resolves canonical ids");
        check(source.info("flt.cut") != nullptr, "hosted parameter source resolves metadata");
        check(!bank.consumeDirty(), "fresh hosted parameter bank is clean");
        cutoff->setValueNotifyingHost(0.25f);
        check(bank.consumeDirty(), "parameter gesture marks hosted bank dirty");
        check(!bank.consumeDirty(), "dirty flag is consumable");

        std::unordered_map<std::string, float> values {{"flt.cut", 4321.0f}};
        bank.load(values);
        auto snap = bank.snapshot();
        check(std::abs(snap["flt.cut"] - 4321.0f) < 1.0f,
              "hosted parameter bank loads and snapshots real values", snap["flt.cut"]);
        check(!bank.consumeDirty(), "programmatic hosted-bank load finishes clean");
    }

    SeqAudioProcessor p;
    p.prepareToPlay(48000.0, 128);
    check(p.conductor().session().name == fable::kDefaultSessionName,
          "SQ-4 boots into the default library session (GLASS BLOOM)");
    // The assertions below are written against the NEON TALE base -- its tempo,
    // clip layout and decay tails -- so pin that explicitly rather than
    // tracking whichever preset is currently the default.
    p.applySessionJson(fable::sessionToJson(fable::factorySession()));
    juce::AudioBuffer<float> buf(2, 128);

    // ---- native hosted device models ------------------------------------
    {
        SeqAudioProcessor hosted;
        hosted.prepareToPlay(48000.0, 128);
        juce::AudioBuffer<float> hostedBuf(2, 128);
        fui::HostedDrumModel drum(hosted);
        check(drum.supportsPoly(), "native SQ-4 supports DR-1 POLY and micro timing");
        {
            drum.setTargetScene(0);
            auto sequence = drum.sequence(); sequence.hasRhythm = true; sequence.configuredLanes = 1;
            auto& lane = sequence.rhythm.lanes[0]; lane.enabled = true; lane.steps = 3;
            lane.mode = fable::DrumRhythmMode::fit; lane.micro = true; lane.delayMs = -12; lane.stepDelayMs[1] = 23;
            check(drum.commitSequence(sequence), "hosted sequence commits notes and metadata together");
            const auto& clip = hosted.conductor().session().scenes[0].clips[0];
            check(clip.hasDrumRhythm && clip.drumRhythm.lanes[0].stepDelayMs[1] == 23,
                "hosted model retains signed timing in the session");
            fable::SessionData restored;
            check(fable::sessionFromJson(fable::sessionToJson(hosted.conductor().session()), restored)
                && restored.scenes[0].clips[0].drumRhythm.lanes[0].delayMs == -12,
                "hosted DR-1 metadata survives session save/load");
            drum.setTargetScene(1); check(!drum.sequence().hasRhythm, "switching scenes clears the inspector metadata");
            drum.setTargetScene(0); check(drum.sequence().rhythm.lanes[0].steps == 3, "returning to a scene restores its POLY settings");
        }
        fui::HostedBassModel bass(hosted);
        fui::HostedWtModel wt2(hosted, 2), wt3(hosted, 3);
        drum.setTargetScene(2);
        bass.setTargetScene(2);
        wt2.setTarget(2);
        wt3.setTarget(2);

        check(drum.capabilities().hosted && !drum.capabilities().ownsTransport,
              "DR-1 model advertises hosted transport semantics");
        check(bass.capabilities().hosted && bass.capabilities().supportsPatternChain,
              "BL-1 model exposes hosted sequence length controls");
        check(wt2.capabilities().hosted && !wt2.capabilities().supportsUserTables,
              "WT-1 model disables hosted user-table mutation");

        const int oldBassBars = bass.clipBars();
        const int resizedBassBars = oldBassBars == fable::SQ_HOSTED_MAX_BARS ? oldBassBars - 1 : oldBassBars + 1;
        bass.setChain(std::vector<int>((size_t)resizedBassBars, 0));
        check(bass.clipBars() == resizedBassBars,
              "SQ-4 hosted length control resizes the focused clip", bass.clipBars());
        bass.setChain(std::vector<int>((size_t)oldBassBars, 0));

        const auto before0 = hosted.debugTrackParams(0);
        const auto before2 = hosted.debugTrackParams(2);
        auto* cutoff = bass.parameters().parameter("flt.cut");
        cutoff->setValueNotifyingHost(cutoff->convertTo0to1(6789.0f));
        bass.flushPendingPatch();
        renderRms(hosted, hostedBuf, 1); // drain the Patch command on the audio thread
        const auto after1 = hosted.debugTrackParams(1);
        check(std::abs(after1[(size_t)fable::BL_FLT_CUT] - 6789.0f) < 2.0f,
              "BL-1 hosted knob edit reaches its engine through the patch FIFO",
              after1[(size_t)fable::BL_FLT_CUT]);
        check(hosted.debugTrackParams(0) == before0 && hosted.debugTrackParams(2) == before2,
              "hosted parameter edit is isolated to the focused track");

        const uint8_t oldDrum = drum.step(0, 0, 0);
        drum.setStep(0, 0, 0, oldDrum == 2 ? 1 : 2);
        check(drum.step(0, 0, 0) != oldDrum,
              "DR-1 native sequencer writes the selected SQ clip bytes");

        auto bassStep = bass.sequenceStep(0, 0);
        bassStep.on = !bassStep.on; bassStep.note = 7; bassStep.acc = true;
        bass.setSequenceStep(0, 0, bassStep);
        const auto bassRead = bass.sequenceStep(0, 0);
        check(bassRead.on == bassStep.on && bassRead.note == 7 && bassRead.acc,
              "BL-1 native sequencer round-trips a hosted clip step");

        auto wtStep = wt2.sequenceStep(0, 1);
        wtStep.on = true; wtStep.note = 9; wtStep.oct = 1; wtStep.duration = 4;
        wt2.setSequenceStep(0, 1, wtStep);
        const auto wtRead = wt2.sequenceStep(0, 1);
        check(wtRead.on && wtRead.note == 9 && wtRead.oct == 1 && wtRead.duration == 4,
              "WT-1 native sequencer round-trips a hosted clip step");
        check(wt3.sequenceStep(0, 1).note != 9 || wt3.sequenceStep(0, 1).duration != 4,
              "WT-1 clip edit remains isolated from the second WT track");

        // The hosted WT-1 editor projects a polyphonic clip step to its first
        // active lane. Editing it must select that same lane and silence every
        // invisible sibling lane, including when the visible note is rested.
        auto chordBytes = hosted.conductor().session().scenes[2].clips[2].bytes;
        const auto setChord = [&] {
            for (int lane = 0; lane < fable::SQ_WT_POLY_LANES; ++lane) {
                const int offset = fable::sqWtNoteIdx(0, 2, lane);
                chordBytes[(size_t)offset] = 1 << 2;
                chordBytes[(size_t)offset + 1] = 0;
                chordBytes[(size_t)offset + 2] = 1;
            }
            const int first = fable::sqWtNoteIdx(0, 2, 0);
            chordBytes[(size_t)first] = 1 | (2 << 2);
            chordBytes[(size_t)first + 1] = 3;
            chordBytes[(size_t)first + 2] = 1;
            const int sibling = fable::sqWtNoteIdx(0, 2, 3);
            chordBytes[(size_t)sibling] = 1 | 2 | (5 << 2);
            chordBytes[(size_t)sibling + 1] = 7;
            chordBytes[(size_t)sibling + 2] = 2;
        };
        const int wtBars = hosted.conductor().session().scenes[2].clips[2].bars;
        setChord();
        hosted.conductor().updateClipBytes(2, 2, chordBytes, wtBars);
        auto chordStep = wt2.sequenceStep(0, 2);
        check(chordStep.on && chordStep.note == 3 && chordStep.oct == 0 && !chordStep.acc
                  && chordStep.duration == 2,
              "WT-1 hosted editor projects the first polyphonic lane");
        chordStep.note = 9; chordStep.oct = -1; chordStep.acc = true; chordStep.duration = 4;
        wt2.setSequenceStep(0, 2, chordStep);
        const auto& editedChord = hosted.conductor().session().scenes[2].clips[2].bytes;
        const int editedFirst = fable::sqWtNoteIdx(0, 2, 0);
        const int editedSibling = fable::sqWtNoteIdx(0, 2, 3);
        check(editedChord[(size_t)editedFirst] == (1 | 2 | (4 << 2))
                  && editedChord[(size_t)editedFirst + 1] == 9
                  && editedChord[(size_t)editedFirst + 2] == 0
                  && editedChord[(size_t)editedSibling] == (1 << 2)
                  && editedChord[(size_t)editedSibling + 1] == 0
                  && editedChord[(size_t)editedSibling + 2] == 1,
              "WT-1 hosted edit updates the displayed lane and clears chord siblings");
        setChord();
        hosted.conductor().updateClipBytes(2, 2, chordBytes, wtBars);
        auto restChord = wt2.sequenceStep(0, 2);
        restChord.on = false;
        wt2.setSequenceStep(0, 2, restChord);
        const auto& restedChord = hosted.conductor().session().scenes[2].clips[2].bytes;
        bool anyChordLaneOn = false;
        for (int lane = 0; lane < fable::SQ_WT_POLY_LANES; ++lane)
            anyChordLaneOn |= (restedChord[(size_t)fable::sqWtNoteIdx(0, 2, lane)] & 1) != 0;
        check(!anyChordLaneOn, "WT-1 hosted rest silences every polyphonic lane");

        wt2.auditionNoteOn(60, 0.8f);
        renderRms(hosted, hostedBuf, 2);
        wt2.auditionNoteOff(60);
        renderRms(hosted, hostedBuf, 1);
        check(hosted.wtVoiceCount(2) >= 0, "WT-1 audition commands cross the audio FIFO safely");
    }

    // ---- clip-library processor boundary --------------------------------
    // Loading is a session mutation, so the existing session/state codecs
    // must persist it without adding library-specific project state.
    {
        SeqAudioProcessor libraryHost;
        libraryHost.prepareToPlay(48000.0, 128);
        const auto patchBefore = libraryHost.conductor().session().tracks[1].patch;
        const auto neighbourBefore = libraryHost.conductor().session().scenes[0].clips[0].bytes;
        check(!libraryHost.conductor().session().scenes[0].hasClip[1],
              "library target starts as an empty focused cell");
        check(libraryHost.loadFactoryClip(0, 1, 8),
              "factory clip API creates a compatible empty cell");
        const auto& loaded = libraryHost.conductor().session().scenes[0].clips[1];
        check(loaded.name == "ACID CRAWL" && loaded.bytes.size() == 48,
              "library load applies entry name, bars, and bytes");
        const auto& patchAfter = libraryHost.conductor().session().tracks[1].patch;
        check(patchAfter.factory == patchBefore.factory && patchAfter.index == patchBefore.index
                  && patchAfter.params == patchBefore.params,
              "library load preserves the focused track patch");
        check(libraryHost.conductor().session().scenes[0].clips[0].bytes == neighbourBefore,
              "library load leaves neighbouring cells unchanged");
        check(!libraryHost.loadFactoryClip(0, 1, 0),
              "processor API rejects an incompatible factory clip machine");

        fable::SessionData jsonRoundTrip;
        check(fable::sessionFromJson(libraryHost.currentSessionJson(), jsonRoundTrip)
                  && jsonRoundTrip.scenes[0].hasClip[1]
                  && jsonRoundTrip.scenes[0].clips[1].name == "ACID CRAWL",
              "loaded library clip persists through session JSON");
        juce::MemoryBlock libraryState;
        libraryHost.getStateInformation(libraryState);
        SeqAudioProcessor restored;
        restored.prepareToPlay(48000.0, 128);
        restored.setStateInformation(libraryState.getData(), (int)libraryState.getSize());
        check(restored.conductor().session().scenes[0].hasClip[1]
                  && restored.conductor().session().scenes[0].clips[1].bytes == loaded.bytes,
              "loaded library clip persists through plugin state");
    }

    // ---- 1. Silent and transport-stopped before any launch, while the audio
    //        engine's shared frame clock keeps running. ----
    check(renderRms(p, buf, 50) < 1e-6, "idle output is silent");
    check(!p.conductor().playing(), "transport starts stopped after power-on");
    check(p.currentFrame.load() >= 50 * 128, "clock advanced while idle",
          p.currentFrame.load());

    // ---- 2. Launch DROP A (scene 2, all four tracks), quant 1 BAR: clips
    //        arm and fire at the next bar boundary, then all tracks are
    //        audible with a live step position. ----
    p.conductor().launchScene(2);
    check(p.conductor().playing(), "scene launch starts stopped transport");
    renderRms(p, buf, 800); // > one bar at 122 bpm / 48k (94,488 frames)
    p.drainAcks();          // the editor timer's job — deliver clipstart acks
    check(p.conductor().ownerOf(0) == 2, "track 0 owned by scene 2",
          p.conductor().ownerOf(0));
    check(p.conductor().ownerOf(3) == 2, "track 3 owned by scene 2",
          p.conductor().ownerOf(3));
    double rms = renderRms(p, buf, 400);
    check(rms > 1e-4, "scene 2 produces audio", rms);
    for (int t = 0; t < 4; ++t)
        check(p.trackRms[t].load() > 1e-6, "track audible", p.trackRms[t].load());
    for (int t = 0; t < 4; ++t)
        check(p.trackStep[t].load() >= 0, "track step position published",
              p.trackStep[t].load());

    if (auto* vol1 = p.apvts.getParameter("vol1")) {
        const float before = p.conductor().trackVol(1);
        vol1->setValueNotifyingHost(vol1->convertTo0to1(0.0f));
        renderRms(p, buf, 100);
        check(p.trackRms[1].load() < 1e-5f,
              "audio-thread musical snapshot mutes an automated fader without timer",
              p.trackRms[1].load());
        check(std::abs(p.conductor().trackVol(1) - before) < 1e-6f,
              "fader audio snapshot does not require message-thread session polling",
              p.conductor().trackVol(1));
        vol1->setValueNotifyingHost(vol1->convertTo0to1(before));
        renderRms(p, buf, 100);
    } else {
        check(false, "vol1 APVTS parameter exists for audio-thread snapshot test");
    }

    // ---- 3. Every sample finite (asserted inside renderRms). ----

    // ---- 4. Mute track 0: its RMS collapses, others keep playing. ----
    p.conductor().toggleTrackMute(0);
    renderRms(p, buf, 400);
    check(p.trackRms[0].load() < 1e-5, "muted track 0 collapses",
          p.trackRms[0].load());
    check(p.trackRms[1].load() > 1e-6, "track 1 keeps playing while 0 muted",
          p.trackRms[1].load());
    p.conductor().toggleTrackMute(0);
    renderRms(p, buf, 200); // let it come back before pausing

    // ---- 5/6. Transport stop is immediate, keeps the engine processing, and
    //          owners clear as the stop acknowledgements arrive. ----
    double f0 = p.currentFrame.load();
    p.conductor().stopTransport();
    check(!p.conductor().playing(), "transport stop enters stopped state");
    renderRms(p, buf, 1200);
    check(p.currentFrame.load() > f0, "audio clock continues while transport is stopped",
          p.currentFrame.load());
    p.drainAcks();
    check(p.conductor().ownerOf(0) == -2, "transport stop clears owner",
          p.conductor().ownerOf(0));
    check(renderRms(p, buf, 400) < 1e-4, "audio decays to silence after transport stop");

    // ---- 7. State round-trip into a fresh processor: an edited clip and the
    //        params survive; garbage state does not crash. This block is the
    //        load-bearing check for the whole rebuild-a-processor-from-state
    //        path (getStateInformation -> setStateInformation -> a fresh
    //        Conductor/engines) — every other setStateInformation scenario
    //        in this file (garbage, layout-guard rejection) only exercises
    //        the reject branch, not a real successful rebuild. ----
    std::printf("\n== state round-trip ==\n");
    auto bytes = fable::sqEmptyClip(fable::Machine::BL1, 1);
    bytes[0] = 1; // step 0 on
    p.conductor().updateClipBytes(1, 1, bytes, 1); // scene 1, track 1 (BASS)
    if (auto* mp = p.apvts.getParameter("master"))
        mp->setValueNotifyingHost(0.5f);

    juce::MemoryBlock state;
    p.getStateInformation(state);
    check(state.getSize() > 0, "state serialises", (double)state.getSize());

    SeqAudioProcessor q;
    q.prepareToPlay(48000.0, 128);
    q.setStateInformation(state.getData(), (int)state.getSize());
    check(q.conductor().session().scenes[1].clips[1].bytes[0] == 1,
          "edited clip byte round-trips",
          q.conductor().session().scenes[1].clips[1].bytes[0]);
    float m2 = q.apvts.getRawParameterValue("master")->load();
    check(std::abs(m2 - 0.5f) < 1e-3f, "master param round-trips", m2);

    q.setStateInformation("garbage", 7); // must not crash
    check(q.getName() == "FableSynth SQ-4", "processor alive after garbage load");

    // ---- 8. Editor: correct logical size, paints without crashing, snapshot PNG. ----
    auto* ed = p.createEditor();
    check(ed != nullptr, "createEditor returns non-null");
    ed->setSize(SeqRack::LW, SeqRack::LH); // 1290 x 722 native rack (both views)
    juce::Image img(juce::Image::ARGB, SeqRack::LW, SeqRack::LH, true);
    { juce::Graphics g(img); ed->paintEntireComponent(g, true); }
    {
        auto dir = juce::File::getCurrentWorkingDirectory().getChildFile("build/fx-visuals");
        dir.createDirectory();
        if (auto out = dir.getChildFile("sq4-session.png").createOutputStream()) {
            out->setPosition(0); out->truncate();
            juce::PNGImageFormat().writeImageToStream(img, *out);
        }
    }
    // background pixel is the theme bg, not uninitialized black-with-alpha-0
    // (4, LH - 4): just inside the rack, below the footer.
    check(img.getPixelAt(4, SeqRack::LH - 4).getAlpha() == 255, "editor background pixel opaque",
          img.getPixelAt(4, SeqRack::LH - 4).getAlpha());

    // ---- 9. Header interactions drive the conductor. ----
    std::printf("\n== header ==\n");
    auto* seqEditor = dynamic_cast<SeqEditor*>(ed);
    check(seqEditor != nullptr, "editor is a SeqEditor");
    auto& hdr = seqEditor->header();
    hdr.quantStep(1);
    check(p.conductor().quant() == fable::Quant::Quarter, "quantStep(+1) advances quant",
          (double)(int)p.conductor().quant());
    hdr.quantStep(-1);
    check(p.conductor().quant() == fable::Quant::Bar, "quantStep(-1) returns to 1 BAR",
          (double)(int)p.conductor().quant());
    hdr.playClick();
    check(p.conductor().playing(), "combined transport button starts playback");
    hdr.playClick();
    check(!p.conductor().playing(), "combined transport button stops playback");

    const auto& sessionLibrary = fable::factorySessionLibrary();
    check(sessionLibrary.size() == 42 && p.getNumPrograms() == 42,
          "SQ-4 ships 40 legacy programs and two authored songs");
    std::map<std::string, int> familyCounts;
    std::set<std::string> rigNames;
    bool rigMetadataValid = true, rigProgramsValid = true, completeSessionContent = true;
    for (const auto& preset : sessionLibrary) {
        familyCounts[preset.family]++;
        rigNames.insert(preset.name);
        if (preset.name.empty() || preset.variation.empty() || preset.tags.empty()
            || preset.energy < 1 || preset.energy > 5
            || !fable::validateSession(preset.session).empty()) rigMetadataValid = false;
        const std::array<int, 4> counts {
            (int)fable::factoryKits().size(), (int)fable::bassFactoryPatches().size(),
            (int)fable::factoryPresets().size(), (int)fable::factoryPresets().size()
        };
        for (int t = 0; t < 4; ++t) {
            const auto& patch = preset.session.tracks[(size_t)t].patch;
            if (patch.index < 0 || patch.index >= counts[(size_t)t]
                || (!patch.factory && patch.params.empty()))
                rigProgramsValid = false;
        }
        for (int t = 0; t < 4; ++t) {
            bool hasPlayableClip = false;
            for (const auto& scene : preset.session.scenes)
                if (scene.hasClip[(size_t)t] && !scene.clips[(size_t)t].bytes.empty())
                    hasPlayableClip = true;
            if (!hasPlayableClip) completeSessionContent = false;
        }
    }
    bool familiesValid = familyCounts.size() == 11;
    for (const auto& [family, count] : familyCounts)
        if (family.empty() || count != (family == "DUB TECHNO" ? 2 : 4)) familiesValid = false;
    check(rigMetadataValid, "every SQ-4 library entry is a valid complete session");
    check(familiesValid, "session library includes the authored dub techno pilot");
    check(rigProgramsValid, "every session references valid device programs");
    check(completeSessionContent, "every session contains playable clips and device patches");
    // Session names are unique. Four-device rig *combinations* are deliberately
    // not required to be unique: the web source of truth (sessionPresets.ts)
    // ships TAPE DISCO and VHS GARDEN on the same {3,7,15,17} rig, distinguished
    // by tempo/swing/harmony/clips rather than device selection.
    check(rigNames.size() == sessionLibrary.size(),
          "session names are unique");

    const auto clipsBeforeRigPatch = p.conductor().session().scenes[2].clips;
    hdr.selectLibrarySession(1);
    check(hdr.libraryForTest().getSelectedId() == 2,
          "SQ-4 library selects the complete NEON CHASE session");
    const std::array<int, 4> neonChase { 13, 2, 3, 40 };
    bool rigMatches = true;
    for (int t = 0; t < 4; ++t) {
        const auto& patch = p.conductor().session().tracks[(size_t)t].patch;
        // Mixdowns embed the patch inline; `index` keeps the factory base.
        if (patch.index != neonChase[(size_t)t]) rigMatches = false;
    }
    check(rigMatches, "session library updates all four device patches");
    bool sessionChangedClips = false;
    for (int t = 0; t < 4; ++t)
        if (p.conductor().session().scenes[2].clips[(size_t)t].bytes
            != clipsBeforeRigPatch[(size_t)t].bytes) sessionChangedClips = true;
    check(sessionChangedClips, "session recall replaces scene clips as well as patches");
    check(p.conductor().session().name == "NEON CHASE"
              && std::abs(p.conductor().session().bpm - sessionLibrary[1].session.bpm) < 1.0e-9,
          "session recall applies global session metadata and tempo");
    auto customizedBytes = p.conductor().session().scenes[0].clips[0].bytes;
    customizedBytes[0] ^= 1u;
    p.conductor().updateClipBytes(0, 0, customizedBytes,
                                  p.conductor().session().scenes[0].clips[0].bars);
    check(p.currentSessionPreset() == -1,
          "editing a recalled clip marks the complete session as CUSTOM");
    hdr.selectLibrarySession(0);
    check(p.currentSessionPreset() == 0, "NEON TALE restores the full factory session");

    p.conductor().launchScene(1);
    renderRms(p, buf, 800);
    p.drainAcks();
    check(p.conductor().ownerOf(0) != -2, "scene launched before stopAllClick",
          p.conductor().ownerOf(0));
    hdr.playClick();
    renderRms(p, buf, 1200);
    p.drainAcks();
    check(!p.conductor().playing(), "header button enters stopped state");
    check(p.conductor().ownerOf(0) == -2, "header stop clears owned tracks",
          p.conductor().ownerOf(0));

    // ---- 10. Track heads: mute/solo reach the conductor; patch stepper swaps sounds. ----
    std::printf("\n== track heads ==\n");
    auto& heads = seqEditor->heads();
    heads.muteClick(0);
    check(p.conductor().trackMuted(0), "muteClick(0) mutes track 0");
    heads.muteClick(0);
    check(!p.conductor().trackMuted(0), "muteClick(0) again unmutes");
    heads.soloClick(1);
    check(p.conductor().soloed(1), "soloClick(1) solos track 1");
    heads.soloClick(1);
    check(!p.conductor().soloed(1), "soloClick(1) again unsolos");
    heads.patchStep(2, 1); // LEAD: preset 3 -> 4; session doc updated
    check(p.conductor().session().tracks[2].patch.index == 4,
          "patchStep(2, +1) advances LEAD's patch index",
          p.conductor().session().tracks[2].patch.index);

    // The session doc updating isn't enough on its own: applyTrackPatch must
    // read the *conductor's* session (the runtime truth) to compute the Cmd
    // it pushes, not a stale processor-owned copy — otherwise the chip shows
    // preset 4 while the engine keeps sounding preset 3. Drain the FIFO
    // (any processBlock does it) and compare the live engine params against
    // preset 4's, computed the same way SeqProcessor does internally.
    renderRms(p, buf, 1);
    auto expected = fable::applyPreset(fable::factoryPresets()[4]);
    auto live = p.debugTrackParams(2);
    bool matches = live.size() == expected.size();
    if (matches)
        for (size_t i = 0; i < live.size(); ++i)
            if (std::abs(live[i] - expected[i]) > 1e-6f) { matches = false; break; }
    check(matches, "patchStep(2, +1) reaches the engine (not just the session doc)");

    // ---- 11. Grid semantics through real click handlers. ----
    std::printf("\n== scene grid + footer ==\n");
    auto& grid = seqEditor->grid();
    auto& footer = seqEditor->footer();

    grid.cellClick(2, 0);                          // launch DROP A drums
    check(p.conductor().queueOf(0) == 2, "cellClick(2,0) queues scene 2 on track 0",
          p.conductor().queueOf(0));
    renderRms(p, buf, 800); p.drainAcks();
    check(p.conductor().ownerOf(0) == 2, "track 0 becomes owned by scene 2 after render",
          p.conductor().ownerOf(0));

    grid.cellClick(2, 0);                          // click a LIVE cell -> stop
    check(p.conductor().queueOf(0) == fable::SQ_STOP, "cellClick(2,0) on a live cell queues a stop",
          p.conductor().queueOf(0));
    check(grid.cellStopping(2, 0), "live cell exposes distinct STOPPING state");
    grid.cellClick(2, 0);                          // duplicate click is guarded
    check(p.conductor().queueOf(0) == fable::SQ_STOP, "second click keeps the existing queued stop",
          p.conductor().queueOf(0));
    renderRms(p, buf, 800); p.drainAcks();

    grid.cellRightClick(0, 1);                     // INTRO empty BASS cell -> pass-through
    bool pass = false;
    for (int x : p.conductor().session().scenes[0].pass) if (x == 1) pass = true;
    check(pass, "cellRightClick on an empty cell toggles pass-through");

    grid.sceneLaunch(3);                           // DROP B
    check(p.conductor().queueOf(0) == 3 && p.conductor().queueOf(3) == 3,
          "sceneLaunch(3) queues every track of scene 3");
    renderRms(p, buf, 800); p.drainAcks();

    // A live cell's audible gate must track mute/solo, not just scene mute
    // (SceneRow.tsx's isTrackAudible) -- exercise it through the real
    // conductor mute toggle rather than probing pixels.
    check(grid.cellAudible(3, 0), "track 0's live cell reads audible before muting");
    p.conductor().toggleTrackMute(0);
    check(!grid.cellAudible(3, 0), "toggleTrackMute(0) flips the live cell's audible gate off");
    p.conductor().toggleTrackMute(0);
    check(grid.cellAudible(3, 0), "unmuting restores the live cell's audible gate");

    // Re-render the snapshot now that scene 3 is live and the INTRO pass-
    // through toggle is set -- a livelier picture than the idle factory grid.
    { juce::Graphics g(img); ed->paintEntireComponent(g, true); }
    if (argc > 1) {
        juce::File out(argv[1]);
        out.deleteFile();
        juce::FileOutputStream os(out);
        juce::PNGImageFormat().writeImageToStream(img, os);
    }

    footer.trackStopClick(3);
    check(p.conductor().queueOf(3) == fable::SQ_STOP, "footer trackStopClick(3) queues a stop");

    footer.stopAllClick();
    renderRms(p, buf, 1200); p.drainAcks();
    check(p.conductor().ownerOf(0) == -2, "footer stopAllClick clears owners",
          p.conductor().ownerOf(0));

    // ---- 12. Focus mode: enter, edit a live clip, doc + engine hot-swap. ----
    std::printf("\n== focus mode ==\n");
    auto* ed2 = seqEditor;
    auto& focusView = ed2->deviceFocus();

    // Focus mode grows the editor window (SeqEditor::growToFocusSize) so the
    // native device body renders near 1:1 -- the `img` snapshot canvas above
    // was sized for the session rack (SeqRack::LW/LH) and is too short once
    // focus mode is entered. Focus-mode snapshots use a canvas matching the
    // editor's *current* (now taller) size instead.
    auto snapshotFocusedEditor = [&](int argvIndex) {
        juce::Image shot(juce::Image::ARGB, ed->getWidth(), ed->getHeight(), true);
        { juce::Graphics g(shot); ed->paintEntireComponent(g, true); }
        if (argc > argvIndex) {
            juce::File out(argv[argvIndex]);
            out.deleteFile();
            juce::FileOutputStream os(out);
            juce::PNGImageFormat().writeImageToStream(shot, os);
        }
    };

    ed2->enterFocus(0, 2);            // DRUMS, DROP A
    focusView.clipSourceForTest().setSelectedId(2, juce::sendNotificationSync);
    check(ed2->focus() == std::make_pair(0, 2), "enterFocus(0,2) targets scene 2 / track 0");
    check(focusView.activeBody() == fui::DeviceFocusView::ActiveBody::drum,
          "DRUMS focus shows the native DR-1 body");
    check(focusView.patchSelectorForTest().isVisible(),
          "native focus keeps a visible device patch selector");
    check(focusView.clipSelectorForTest().isVisible()
              && focusView.clipSelectorForTest().getNumItems() == 32,
          "clip browser shows only the eight DR-1 factory clips");
    check(focusView.clipTargetForTest().contains("DROP A")
              && focusView.clipTargetForTest().contains("DRUMS"),
          "clip browser identifies its target scene and track");
    check(focusView.clipMetadataForTest().isNotEmpty()
              && focusView.clipActionsForTest().isVisible(),
          "DR-1 clip browser keeps metadata and utilities in one action menu");

    // Applying a per-pad patch makes the enclosing session custom. The SQ-4
    // library synchronizer must not mistake that local edit for an external
    // session recall and reload the old bank over it; likewise the pad-patch
    // strip must retain the selected patch instead of clearing it next tick.
    hdr.selectLibrarySession(0);
    const auto padPatchRevision = focusView.drumModelForTest().patchContextRevision();
    focusView.drumModelForTest().applyFactoryPadPatch(0);
    hdr.syncLibraryForTest();
    const auto expectedPadValues = fable::applyPatchToPad(0, fable::factoryPatches()[0]);
    const auto& expectedPadValue = expectedPadValues.front();
    const auto& expectedPadInfo = fable::drumParamInfo()[(size_t)expectedPadValue.first];
    const auto& inlinePadPatch = p.conductor().session().tracks[0].patch;
    const auto storedPadValue = inlinePadPatch.params.find(expectedPadInfo.pid);
    check(!inlinePadPatch.factory && storedPadValue != inlinePadPatch.params.end()
              && std::abs(storedPadValue->second - expectedPadValue.second) < 1.0e-6f,
          "SQ-4 pad patch remains committed after the session library sync");
    check(focusView.drumModelForTest().patchContextRevision() == padPatchRevision,
          "applying a pad patch does not immediately invalidate its own readout");

    const int drumProgram = focusView.drumModelForTest().currentProgram();
    const int nextDrumProgram = drumProgram < 0 ? 1
        : (drumProgram + 1) % focusView.drumModelForTest().numPrograms();
    focusView.patchSelectorForTest().setSelectedId(nextDrumProgram + 1,
                                                   juce::sendNotificationSync);
    check(p.conductor().session().tracks[0].patch.factory
              && p.conductor().session().tracks[0].patch.index == nextDrumProgram,
          "DR-1 patch selector updates the SQ-4 track patch");
    p.setTrackInlineParams(0, p.trackParameterValues(0));
    focusView.reloadPatchesFromSession();
    check(focusView.drumModelForTest().currentProgram() == -1
              && focusView.patchSelectorForTest().getText() == "CUSTOM",
          "DR-1 inline patch is shown as CUSTOM");
    focusView.patchSelectorForTest().setSelectedId(nextDrumProgram + 1,
                                                   juce::sendNotificationSync);
    grid.cellClick(2, 0);            // launch DROP A drums so the edited clip is live
    renderRms(p, buf, 800); p.drainAcks();
    check(p.conductor().ownerOf(0) == 2, "DROP A drums are live before editing",
          p.conductor().ownerOf(0));

    auto before = p.conductor().session().scenes[2].clips[0].bytes;
    const auto drumValue = focusView.drumModelForTest().step(0, 5, 3);
    focusView.drumModelForTest().setStep(0, 5, 3, drumValue == 2 ? 1 : 2);
    auto after = p.conductor().session().scenes[2].clips[0].bytes;
    check(before != after, "toggleDrumCell mutates the live clip's bytes");
    check(after[(size_t)fable::sqDr1Idx(0, 5, 3)] != before[(size_t)fable::sqDr1Idx(0, 5, 3)],
          "edit lands exactly at sqDr1Idx(0,5,3)");
    // audio keeps running (phase preserved by ClipHost::updateClip — Task 2 case 6)
    check(renderRms(p, buf, 200) > 1e-5, "audio keeps running through the live edit");

    const auto drumPatchBeforeClipLoad = p.conductor().session().tracks[0].patch;
    const auto bassNeighbourBeforeClipLoad = p.conductor().session().scenes[2].clips[1].bytes;
    focusView.clipSelectorForTest().setSelectedId(2, juce::sendNotificationSync); // 808 FLOOR
    check(p.conductor().session().scenes[2].clips[0].name == "808 FLOOR",
          "selecting a library clip immediately replaces the focused live cell");
    check(p.conductor().session().tracks[0].patch.factory == drumPatchBeforeClipLoad.factory
              && p.conductor().session().tracks[0].patch.index == drumPatchBeforeClipLoad.index
              && p.conductor().session().tracks[0].patch.params == drumPatchBeforeClipLoad.params,
          "native clip selection preserves the focused device patch");
    check(p.conductor().session().scenes[2].clips[1].bytes == bassNeighbourBeforeClipLoad,
          "native clip selection leaves neighbouring cells unchanged");
    check(renderRms(p, buf, 200) > 1e-5,
          "native factory selection keeps live playback running through hot-update");

    // focus rules: head switch keeps scene, explicit scene wins, exit remembers.
    ed2->enterFocus(1);
    focusView.clipSourceForTest().setSelectedId(2, juce::sendNotificationSync);
    check(ed2->focus() == std::make_pair(1, 2), "switching heads keeps the scene");

    // Focus strip trigger zones (railTrigger[s]): geometry contract -- each
    // sits ahead of its retarget chip (railChip[s]) and stays inside the
    // strip -- then a routed click (railTriggerClick, the same handle
    // mouseDown's singleRow_ branch calls) launches without retargeting.
    bool railTriggersNonEmpty = true, railTriggersAheadOfChips = true;
    for (int s = 0; s < 6; ++s) {
        if (grid.railTriggerR(s).getWidth() <= 0 || grid.railTriggerR(s).getHeight() <= 0)
            railTriggersNonEmpty = false;
        if (grid.railTriggerR(s).getRight() > grid.railChipR(s).getX())
            railTriggersAheadOfChips = false;
    }
    check(railTriggersNonEmpty, "every railTrigger(s) has non-empty geometry");
    check(railTriggersAheadOfChips, "every railTrigger(s) sits ahead of its retarget chip");
    // Rail clip progress (.sq-rail-progress): the focused track's playhead,
    // drawn only on the chip that owns it, and only while it is playing.
    {
        // focus() is (track, scene).
        const int focusTrackIdx = ed2->focus().first, focusScene = ed2->focus().second;
        check(grid.railProgress(focusScene) < 0.0f,
              "no rail progress before the focused track is playing", grid.railProgress(focusScene));
        grid.railTriggerClick(focusScene);
        renderRms(p, buf, 96000); p.drainAcks();    // ~2s: past the launch boundary
        check(p.conductor().ownerOf(focusTrackIdx) == focusScene,
              "the focused track's clip is playing", p.conductor().ownerOf(focusTrackIdx));
        const float prog = grid.railProgress(focusScene);
        check(prog >= 0.0f && prog <= 1.0f, "rail progress is a 0..1 fraction while playing", prog);
        bool otherChipsClear = true;
        for (int s = 0; s < 6; ++s)
            if (s != focusScene && grid.railProgress(s) >= 0.0f) otherChipsClear = false;
        check(otherChipsClear, "only the owning chip draws the playhead");
        footer.stopAllClick();
        renderRms(p, buf, 4800); p.drainAcks();
        check(grid.railProgress(focusScene) < 0.0f, "rail progress clears when the track stops",
              grid.railProgress(focusScene));
    }

    grid.railTriggerClick(3);                      // DROP B, does not retarget focus
    check(p.conductor().queueOf(0) == 3 && p.conductor().queueOf(3) == 3,
          "railTriggerClick(3) queues every track of scene 3 (sceneLaunch semantics)");
    check(ed2->focus() == std::make_pair(1, 2),
          "railTriggerClick does not retarget the focused scene/track");
    renderRms(p, buf, 800); p.drainAcks();
    footer.stopAllClick();
    renderRms(p, buf, 1200); p.drainAcks();
    check(p.conductor().ownerOf(0) == -2, "stopAllClick clears the rail-trigger launch",
          p.conductor().ownerOf(0));

    check(focusView.activeBody() == fui::DeviceFocusView::ActiveBody::bass,
          "head switch replaces DR-1 with the native BL-1 body");
    const int bassProgram = focusView.bassModelForTest().currentProgram();
    const int nextBassProgram = (bassProgram + 1) % focusView.bassModelForTest().numPrograms();
    focusView.patchSelectorForTest().setSelectedId(nextBassProgram + 1,
                                                   juce::sendNotificationSync);
    check(p.conductor().session().tracks[1].patch.factory
              && p.conductor().session().tracks[1].patch.index == nextBassProgram,
          "BL-1 patch selector updates the SQ-4 track patch");
    p.setTrackInlineParams(1, p.trackParameterValues(1));
    focusView.reloadPatchesFromSession();
    check(focusView.bassModelForTest().currentProgram() == -1
              && focusView.patchSelectorForTest().getText() == "CUSTOM",
          "BL-1 inline patch is shown as CUSTOM");
    focusView.patchSelectorForTest().setSelectedId(nextBassProgram + 1,
                                                   juce::sendNotificationSync);

    check(focusView.clipSelectorForTest().getNumItems() == 20,
          "BL-1 focus filters its factory clips without auxiliary load controls");
    const auto bassPatchBeforeClipLoad = p.conductor().session().tracks[1].patch;
    focusView.clipSelectorForTest().setSelectedId(1, juce::sendNotificationSync); // ACID CRAWL
    check(p.conductor().session().scenes[2].clips[1].name == "ACID CRAWL",
          "native note-clip selection applies the factory entry");
    check(p.conductor().session().tracks[1].patch.factory == bassPatchBeforeClipLoad.factory
              && p.conductor().session().tracks[1].patch.index == bassPatchBeforeClipLoad.index
              && p.conductor().session().tracks[1].patch.params == bassPatchBeforeClipLoad.params,
          "native clip selection preserves the BL-1 patch");

    // BL-1 native sequencer: exact byte encoding at sqNoteIdx. Focus is
    // BASS / DROP A, just loaded as ACID CRAWL whose step 5 is a rest (the
    // generated NEON DRIVE line fills every 16th, so the library session has
    // none); edit that rest with the same model used by PitchSeqView.
    auto noteByte = [&](int off) {
        return p.conductor().session().scenes[2].clips[1].bytes[(size_t)(fable::sqNoteIdx(0, 5) + off)];
    };
    check((noteByte(0) & 1) == 0, "note step 5 starts as a rest", noteByte(0));
    fable::BassSeqStep nativeBass;
    nativeBass.on = true; nativeBass.note = 7; nativeBass.oct = -1;
    nativeBass.acc = true; nativeBass.slide = true;
    focusView.bassModelForTest().setSequenceStep(0, 5, nativeBass);
    // BL-1 packs slide in the NOTE byte (bit 7), duration in flag bits 2-7
    // (BassPatches.h) — the same packed layout the web uses.
    check(noteByte(0) == (1 | 2 | (1 << 2)), "native BL-1 writes on/accent/duration-1 flags", noteByte(0));
    check(noteByte(1) == (7 | 0x80), "native BL-1 writes the pitch lane + slide bit", noteByte(1));
    check(noteByte(2) == 0, "native BL-1 writes octave as oct+1", noteByte(2));

    snapshotFocusedEditor(3); // BASS / ACID 303 focus: the 12-lane pitch + OCT/ACC/TIE editor

    // Locked (>4-bar) clip: view-only. Edits and the bars stepper are ignored,
    // the clip keeps its length, and the lock-banner paint path (no chips) runs.
    // The generated library ships only 4-bar clips, so double the BREAK pad
    // chords into an 8-bar clip first — the same shape session recall installs.
    {
        const auto fourBars = p.conductor().session().scenes[4].clips[3].bytes;
        auto eightBars = fourBars;
        eightBars.insert(eightBars.end(), fourBars.begin(), fourBars.end());
        p.conductor().updateClipBytes(4, 3, eightBars, 8);
    }
    ed2->enterFocus(3, 4);                 // PADS / BREAK, now 8 bars
    check(ed2->focus() == std::make_pair(3, 4), "enterFocus(3,4) targets the 8-bar locked pad clip");
    check(focusView.activeBody() == fui::DeviceFocusView::ActiveBody::wt3,
          "PADS focus shows the second native WT-1 body");
    auto locked0 = p.conductor().session().scenes[4].clips[3].bytes;
    auto lockedStep = focusView.wt3ModelForTest().sequenceStep(0, 0);
    lockedStep.on = !lockedStep.on;
    focusView.wt3ModelForTest().setSequenceStep(0, 0, lockedStep);
    check(p.conductor().session().scenes[4].clips[3].bytes == locked0,
          "native device edits are ignored on an over-four-bar view-only clip");
    check(p.conductor().session().scenes[4].clips[3].bars == 8, "locked clip keeps its 8 bars");
    snapshotFocusedEditor(4); // lock-banner paint, no chips

    ed2->enterFocus(1, 2);                 // back to BASS / DROP A for the following checks
    ed2->focusScene(4);
    check(ed2->focus() == std::make_pair(1, 4), "focusScene(4) moves the scene, keeps the track");
    ed2->exitFocus();
    check(ed2->focus() == std::make_pair(-1, -1), "exitFocus returns to session mode");
    ed2->enterFocus(1);
    check(ed2->focus() == std::make_pair(1, 4), "re-entering remembers the last focus scene");

    // ---- 12b. Preset browsers inside the focus view (session patches) ----
    std::printf("\n== SQ-4 preset browsers ==\n");
    {
        const auto vis = juce::File::getCurrentWorkingDirectory().getChildFile("build/browser-visuals");
        vis.createDirectory();
        const auto favFile = vis.getChildFile("sq4-favorites.settings");
        favFile.deleteFile();
        fui::BrowserFavorites::overrideFile() = favFile;
        auto shoot = [&](const char* name) {
            juce::Image shot(juce::Image::ARGB, ed->getWidth(), ed->getHeight(), true);
            { juce::Graphics g(shot); ed->paintEntireComponent(g, true); }
            juce::File out = vis.getChildFile(name);
            out.deleteFile();
            juce::FileOutputStream os(out);
            juce::PNGImageFormat().writeImageToStream(shot, os);
            std::printf("  wrote %s (%dx%d)\n", out.getFullPathName().toRawUTF8(), shot.getWidth(), shot.getHeight());
        };
        auto samePatch = [](const fable::PatchRef& a, const fable::PatchRef& b) {
            return a.factory == b.factory && a.index == b.index && a.params == b.params;
        };
        auto findButton = [](juce::Component& root, const juce::String& name) {
            std::function<juce::Button*(juce::Component&)> walk = [&](juce::Component& c) -> juce::Button* {
                for (int i = 0; i < c.getNumChildComponents(); ++i) {
                    auto* child = c.getChildComponent(i);
                    if (auto* b = dynamic_cast<juce::Button*>(child); b && b->getName() == name) return b;
                    if (auto* n = walk(*child)) return n;
                }
                return nullptr;
            };
            return walk(root);
        };
        auto stopTransport = [&] { p.conductor().stopTransport(); renderRms(p, buf, 40); p.drainAcks(); };

        struct Case { int track; fui::DeviceFocusView::Drawer drawer; bool vary; const char* label; const char* png; };
        const Case cases[] = {
            { 0, fui::DeviceFocusView::Drawer::kit,  false, "DR-1 kit",   "sq4-dr1-kit-browser.png" },
            { 1, fui::DeviceFocusView::Drawer::bass, true,  "BL-1",       "sq4-bl1-browser.png" },
            { 2, fui::DeviceFocusView::Drawer::wt2,  true,  "WT-1 (T3)",  "sq4-wt1-browser.png" },
        };
        for (const auto& cs : cases) {
            const auto name = [&](const char* m) { static std::string b; b = std::string(cs.label) + ": " + m; return b.c_str(); };
            stopTransport();
            ed2->enterFocus(cs.track, 2);
            focusView.flushPendingPatches();
            auto& br = focusView.drawer(cs.drawer);
            auto& ad = focusView.drawerAdapter(cs.drawer);
            auto& browse = focusView.browseButtonForTest();
            check(browse.isVisible() && browse.getName() == "BROWSE", name("the focus toolbar shows BROWSE after the PATCH stepper"));
            check(browse.getX() > focusView.patchSelectorForTest().getRight(), name("BROWSE sits right of the patch selector"));
            browse.onClick();
            check(br.isOpen() && browse.getToggleState(), name("BROWSE opens the drawer"));
            const int n = (int)ad.items().size();
            int untagged = 0;
            for (const auto& it : ad.items()) if (it.role.isEmpty()) ++untagged;
            check(n >= 3 && untagged == 0 && br.visibleCount() == n, name("drawer lists factory items only, all tagged"), n);

            // load a factory item: the track patch becomes that factory index
            const auto original = p.trackPatch(cs.track);
            const int item = (original.index + 2) % n;
            br.selectItem(item);
            check(p.trackPatch(cs.track).factory && p.trackPatch(cs.track).index == item, name("a row click makes the track patch that factory index"), p.trackPatch(cs.track).index);
            br.keep();
            const auto kept = p.trackPatch(cs.track);
            if (cs.vary) {
                br.vary();
                focusView.flushPendingPatches();
                const auto varied = p.trackPatch(cs.track);
                check(!varied.factory && varied.index == item && !varied.params.empty(), name("VARY writes an inline patch and keeps the base"), varied.index);
                check(br.mode() == fui::PresetBrowser::Mode::Variant, name("VARY enters VARIANT"));
            }
            br.selectItem((item + 1) % n);
            br.revert();
            focusView.flushPendingPatches();
            check(samePatch(p.trackPatch(cs.track), kept), name("REVERT restores the exact kept patch"));
            check(br.shownItem() == item, name("the list marks the restored item"), br.shownItem());

            // an inline (edited) patch comes back as the same inline patch, not a factory one
            std::unordered_map<std::string, float> edit;
            if (cs.track == 0) edit = p.trackParameterValues(0);
            else edit = p.trackParameterValues(cs.track);
            const char* knob = cs.track == 1 ? "flt.cut" : cs.track == 0 ? "pad15.flt.cut" : "filter.cutoff";
            edit[knob] = edit[knob] * 0.9f;
            p.setTrackInlineParams(cs.track, edit);
            focusView.reloadPatchesFromSession();
            const auto inlineBefore = p.trackPatch(cs.track);
            br.keep();
            br.selectItem((item + 2) % n);
            br.revert();
            focusView.flushPendingPatches();
            check(!inlineBefore.factory && samePatch(p.trackPatch(cs.track), inlineBefore), name("REVERT restores an inline patch exactly"));

            // audition: blocked while the SQ-4 transport plays, allowed when stopped
            br.keep();
            br.selectItem(item);
            check(br.pendingAuditionCount() > 0, name("a row click schedules the phrase while stopped"), br.pendingAuditionCount());
            br.flushAudition();
            renderRms(p, buf, 4);
            p.conductor().launchScene(2);
            check(p.conductor().playing() && ad.auditionBlocked(), name("audition is blocked while the SQ-4 transport plays"));
            br.selectItem((item + 1) % n);
            check(br.pendingAuditionCount() == 0, name("no audition while the transport plays"), br.pendingAuditionCount());
            check(ad.auditionHint(true).startsWith("Stop SQ-4 to hear"), name("the hint says to stop SQ-4"));
            stopTransport();

            // layout: the drawer fits the device panel and CLOSE stays reachable
            const auto b = br.getBounds();
            auto* closeBtn = findButton(br, "CLOSE");
            check(b.getX() >= 0 && b.getY() >= 0 && b.getRight() <= focusView.getWidth() && b.getBottom() <= focusView.getHeight(),
                  name("the drawer fits inside the focus view"), b.getBottom());
            check(closeBtn && closeBtn->isVisible()
                      && focusView.getLocalArea(&br, closeBtn->getBounds()).getBottom() <= focusView.getHeight(),
                  name("CLOSE is visible inside the device panel"));
            br.selectItem(item);
            shoot(cs.png);
            if (closeBtn) closeBtn->onClick();
            check(!br.isOpen() && !browse.getToggleState(), name("CLOSE hides the drawer"));
            p.setTrackFactoryPatch(cs.track, original.index);   // leave the session as found
            focusView.reloadPatchesFromSession();
        }

        // DR-1: pad patches in hosted EDIT mode, one drawer at a time
        stopTransport();
        ed2->enterFocus(0, 2);
        focusView.flushPendingPatches();
        auto& selBar = focusView.drumBodyForTest().selBarView();
        check(selBar.browseVisible(), "SQ-4 DR-1 pad bar shows BROWSE in EDIT mode");
        auto& kitBr = focusView.drawer(fui::DeviceFocusView::Drawer::kit);
        auto& padBr = focusView.drawer(fui::DeviceFocusView::Drawer::pad);
        focusView.browseButtonForTest().onClick();
        check(kitBr.isOpen() && !padBr.isOpen(), "DR-1 patch BROWSE opens the kit drawer only");
        selBar.onBrowse();
        check(padBr.isOpen() && !kitBr.isOpen() && focusView.openDrawerCount() == 1, "pad BROWSE closes the kit drawer: one DR-1 drawer at a time");
        check(!focusView.browseButtonForTest().getToggleState() && selBar.browseOpen(), "BROWSE toggle states follow the open drawer");
        focusView.browseButtonForTest().onClick();
        check(kitBr.isOpen() && !padBr.isOpen() && focusView.openDrawerCount() == 1, "kit BROWSE closes the pad drawer");
        selBar.onBrowse();

        const int pad = focusView.drumModelForTest().selectedPad();
        const auto readPad = [&] {
            std::vector<float> v;
            auto values = p.trackParameterValues(0);
            for (const auto& d : fable::drumParamInfo())
                if (d.id / fable::DPAD_NFIELDS == pad && d.id < fable::DG_SEQ_BPM) v.push_back(values[d.pid]);
            return v;
        };
        const auto otherPads = [&] {
            std::vector<float> v;
            auto values = p.trackParameterValues(0);
            for (const auto& d : fable::drumParamInfo())
                if (d.id / fable::DPAD_NFIELDS != pad || d.id >= fable::DG_SEQ_BPM) v.push_back(values[d.pid]);
            return v;
        };
        auto nearEqual = [](const std::vector<float>& a, const std::vector<float>& b) {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i)
                if (std::abs(a[i] - b[i]) > 1.0e-4f * std::max(1.0f, std::abs(b[i]))) return false;
            return true;
        };
        const auto padBefore = readPad();
        const auto othersBefore = otherPads();
        padBr.selectItem(2);
        focusView.flushPendingPatches();
        const auto padAfter = readPad();
        check(!nearEqual(padAfter, padBefore), "a pad patch changes the selected pad's sound through the device parameters");
        check(nearEqual(otherPads(), othersBefore), "a pad patch leaves every other pad untouched");
        check(!p.trackPatch(0).factory, "the pad edit reaches the session as an inline patch");
        padBr.keep();
        padBr.vary();
        focusView.flushPendingPatches();
        padBr.revert();
        focusView.flushPendingPatches();
        check(nearEqual(readPad(), padAfter), "REVERT restores the pad patch exactly");
        p.conductor().launchScene(2);
        padBr.selectItem(3);
        check(padBr.pendingAuditionCount() == 0, "no pad audition while the transport plays");
        stopTransport();
        shoot("sq4-dr1-pad-browser.png");
        const auto padBounds = padBr.getBounds();
        check(padBounds.getBottom() <= focusView.getHeight() && findButton(padBr, "CLOSE") != nullptr, "the pad drawer fits inside the device panel");
        focusView.closeBrowsers();
        check(focusView.openDrawerCount() == 0, "closeBrowsers closes every drawer");

        // DR-1 pattern library in hosted EDIT mode: a row rewrites the focused scene's clip.
        {
            const int scene = 2;
            const auto clipNow = [&] { return p.conductor().session().scenes[(size_t)scene].clips[0]; };
            const auto before = clipNow();
            const auto patchBefore = p.trackPatch(0);
            const double bpmBefore = p.conductor().session().bpm;
            auto& stepSeq = focusView.drumBodyForTest().stepSeqView();
            if (auto* page = findButton(focusView.drumBodyForTest(), "SEQUENCER"); page && page->onClick) page->onClick();
            check(stepSeq.patternsButton().isVisible(), "SQ-4 DR-1 step sequencer head shows PATTERNS");
            auto& patBr = focusView.drawer(fui::DeviceFocusView::Drawer::pattern);
            focusView.browseButtonForTest().onClick();
            stepSeq.patternsButton().onClick();
            check(patBr.isOpen() && focusView.openDrawerCount() == 1 && stepSeq.patternsButton().getToggleState()
                  && !focusView.browseButtonForTest().getToggleState(), "PATTERNS opens the pattern drawer and closes the kit drawer");
            const auto& lib = fable::patternLibrary();
            check(focusView.drawerAdapter(fui::DeviceFocusView::Drawer::pattern).items().size() == lib.size() && lib.size() == 488,
                  "hosted pattern drawer lists the 488 library patterns", (double)lib.size());
            p.conductor().launchScene(scene);
            renderRms(p, buf, 40); p.drainAcks();
            check(p.conductor().ownerOf(0) == scene, "scene 2 owns the DR-1 track before the load", p.conductor().ownerOf(0));
            const int item = 8 * 20 + 1;   // BREAKBEAT · VARIATION (four bars)
            patBr.selectItem(item);
            renderRms(p, buf, 20); p.drainAcks();
            auto loaded = clipNow();
            check(loaded.bars == 4 && std::equal(loaded.bytes.begin(), loaded.bytes.begin() + 1024, lib[(size_t)item].steps.begin())
                  && !loaded.hasDrumRhythm, "a hosted load writes the library bars into the scene clip");
            check(samePatch(p.trackPatch(0), patchBefore) && p.conductor().session().bpm == bpmBefore,
                  "a hosted load keeps the session kit patch and BPM");
            check(p.conductor().ownerOf(0) == scene, "the playing scene keeps playback ownership after the load", p.conductor().ownerOf(0));
            check(patBr.pendingAuditionCount() == 0, "hosted: the clip plays the pattern in place, no one-shot audition");
            patBr.selectItem(item - 1 + 7);   // BREAKBEAT · MINIMAL: one bar
            renderRms(p, buf, 20); p.drainAcks();
            check(clipNow().bars == 1 && focusView.drumModelForTest().chain() == std::vector<int>{ 0 },
                  "a one-bar section sets the hosted clip length to one bar (web sequenceChain rule)", clipNow().bars);
            patBr.selectItem(item);
            shoot("sq4-dr1-pattern-browser.png");
            check(patBr.getBounds().getBottom() <= focusView.getHeight(), "the pattern drawer fits inside the device panel");
            patBr.revert();
            renderRms(p, buf, 20); p.drainAcks();
            const auto reverted = clipNow();
            check(reverted.bars == before.bars && reverted.bytes == before.bytes && reverted.hasDrumRhythm == before.hasDrumRhythm,
                  "hosted REVERT restores the scene clip exactly");
            check(p.conductor().ownerOf(0) == scene, "REVERT keeps playback ownership");
            stopTransport();
            if (auto* page = findButton(focusView.drumBodyForTest(), "EDIT"); page && page->onClick) page->onClick();
            focusView.closeBrowsers();
            check(!stepSeq.patternsButton().getToggleState() && focusView.openDrawerCount() == 0, "closeBrowsers resets PATTERNS");
        }
        p.setTrackFactoryPatch(0, 0);
        focusView.reloadPatchesFromSession();
        ed2->exitFocus();
        fui::BrowserFavorites::overrideFile() = juce::File();
    }

    // create a clip on an empty cell (LEAD / INTRO).
    ed2->enterFocus(2, 0);
    check(ed2->focus() == std::make_pair(2, 0), "enterFocus(2,0) targets the empty LEAD/INTRO cell");
    check(focusView.activeBody() == fui::DeviceFocusView::ActiveBody::wt2,
          "LEAD focus shows the first native WT-1 body");
    const int wtProgram = focusView.wt2ModelForTest().currentProgram();
    const int nextWtProgram = (wtProgram + 1) % focusView.wt2ModelForTest().numPrograms();
    focusView.patchSelectorForTest().setSelectedId(nextWtProgram + 1,
                                                   juce::sendNotificationSync);
    check(p.conductor().session().tracks[2].patch.factory
              && p.conductor().session().tracks[2].patch.index == nextWtProgram,
          "WT-1 patch selector updates the focused SQ-4 track patch");
    check(!p.conductor().session().scenes[0].hasClip[2], "LEAD/INTRO starts empty");
    focusView.wt2ModelForTest().createTargetClip();
    check(p.conductor().session().scenes[0].hasClip[2], "native focus create action writes a clip into the doc");

    // Focus-mode snapshot: the DRUMS / DROP A clip editor over the live scene.
    ed2->enterFocus(0, 2);
    check(focusView.activeBodyComponent() == &focusView.drumBodyForTest(),
          "focus container exposes exactly the active native body");
    ed2->resized();
    snapshotFocusedEditor(2); // DRUMS / DROP A clip editor over the live scene
    for (int track = 0; track < 4; ++track) {
        ed2->enterFocus(track, 2);
        auto* body = focusView.activeBodyComponent();
        auto* tabs = findFxComponent<juce::TextButton>(*body,
                                                        track == 0 ? "PAD FX" : "FX CHAIN");
        auto* chain = findFxComponent<fui::FxChain>(*body);
        check(tabs != nullptr && chain != nullptr, "hosted device exposes its dedicated FX workspace", track);
        if (tabs != nullptr && chain != nullptr) {
            tabs->setToggleState(true, juce::dontSendNotification);
            tabs->onClick();
            focusView.resized();
            auto& viewport = focusView.deviceViewportForTest();
            check(chain->isVisible() && chain->getHeight() >= 550,
                  "hosted FX page has room for the web visualizers", track);
            check(viewport.getViewedComponent() != nullptr
                      && viewport.getViewedComponent()->getHeight() <= viewport.getHeight(),
                  "hosted FX page fits inside the focus viewport without vertical clipping", track);
            if (track == 0) chain->setPad(0, "KICK");
            auto* eq = findFxComponent<fui::FxModuleView>(*chain, "EQ visual FX");
            check(eq != nullptr, "every hosted instrument has interactive EQ", track);
            if (eq != nullptr) {
                eq->keyPressed(juce::KeyPress(juce::KeyPress::homeKey));
                eq->keyPressed(juce::KeyPress(juce::KeyPress::upKey));
                if (track == 0) focusView.drumModelForTest().flushPendingPatch();
                else if (track == 1) focusView.bassModelForTest().flushPendingPatch();
                else if (track == 2) focusView.wt2ModelForTest().flushPendingPatch();
                else focusView.wt3ModelForTest().flushPendingPatch();
                const auto values = p.trackParameterValues(track);
                const auto found = values.find(track == 0 ? "pad0.fx.eq.mid" : "fx.eq.mid");
                check(found != values.end() && std::abs(found->second - .5f) < 1e-5f,
                      "hosted EQ edits reach the SQ-4 inline sound", track);
            }
            auto dir = juce::File::getCurrentWorkingDirectory().getChildFile("build/fx-visuals");
            dir.createDirectory();
            if (auto out = dir.getChildFile("sq4-fx-track-" + juce::String(track) + ".png").createOutputStream()) {
                out->setPosition(0); out->truncate();
                juce::PNGImageFormat().writeImageToStream(ed2->createComponentSnapshot(ed2->getLocalBounds()), *out);
            }
            if (track == 0) {
                if (auto* groupTab = findFxComponent<juce::TextButton>(*body, "GROUP FX")) {
                    groupTab->setToggleState(true, juce::dontSendNotification);
                    groupTab->onClick();
                    focusView.resized();
                    check(viewport.getViewedComponent() != nullptr
                              && viewport.getViewedComponent()->getHeight() <= viewport.getHeight(),
                          "DR-1 GROUP FX fits inside the focus viewport without vertical clipping");
                    if (auto out = dir.getChildFile("sq4-fx-track-0-group.png").createOutputStream()) {
                        out->setPosition(0); out->truncate();
                        juce::PNGImageFormat().writeImageToStream(ed2->createComponentSnapshot(ed2->getLocalBounds()), *out);
                    }
                }
            }
        }
    }
    for (int track = 1; track < 4; ++track) {
        // NEON TALE's pad comps in this scene; the tab checks start from a switched-off arp.
        if (auto off = p.conductor().session().scenes[2].clips[(size_t)track].arp; off.enabled) {
            off.enabled = false; p.conductor().updateClipArp(2, track, off);
        }
        ed2->enterFocus(track, 2);
        auto* body = focusView.activeBodyComponent();
        auto* mode = findFxComponent<juce::TextButton>(*body, "ARP");
        auto* arp = findFxComponent<fui::ArpPanel>(*body);
        auto before = p.conductor().session().scenes[2].clips[(size_t)track];
        check(mode && arp, "SQ melodic editors expose dedicated SEQUENCER/ARP tabs", track);
        auto* arpLed = findFxComponent<fui::PowerButton>(*body, "Arpeggiator on/off");
        check(arpLed != nullptr, "SQ ARP tab has an on/off LED", track);
        if (mode && arp && arpLed) {
            mode->onClick();
            check(arp->isVisible() && !p.conductor().session().scenes[2].clips[(size_t)track].arp.enabled,
                  "SQ ARP tab shows the arp without enabling it", track);
            const auto at = arpLed->getLocalBounds().getCentre().toFloat();
            arpLed->mouseDown(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), at, {}, 1, 0, 0, 0, 0,
                                               arpLed, arpLed, juce::Time::getCurrentTime(), at, juce::Time::getCurrentTime(), 1, false));
            check(p.conductor().session().scenes[2].clips[(size_t)track].arp.enabled,
                  "SQ ARP LED enables only the selected clip", track);
            auto* input = findFxComponent<fui::arp::Segmented>(*arp, "Arpeggiator input");
            check(input && input->button(1) && input->button(3) && !input->button(2),
                  "SQ arp offers portable note lists and chord tracks, not played keys", track);
            auto* rate = findFxComponent<juce::ComboBox>(*arp, "Arpeggiator rate");
            if (rate) rate->setSelectedId(7, juce::sendNotificationSync);
            const auto& clip = p.conductor().session().scenes[2].clips[(size_t)track];
            check(rate && std::abs(clip.arp.rate - 1.0 / 6) < 1e-12 && clip.bytes == before.bytes,
                  "SQ arp rate edits preserve written pattern bytes", track);
            auto dir = juce::File::getCurrentWorkingDirectory().getChildFile("build/fx-visuals");
            dir.createDirectory();
            focusView.resized(); // the app's visual timer applies the page height
            if (auto out = dir.getChildFile("sq4-arp-track-" + juce::String(track) + ".png").createOutputStream()) {
                out->setPosition(0); out->truncate();
                juce::PNGImageFormat().writeImageToStream(ed2->createComponentSnapshot(ed2->getLocalBounds()), *out);
            }
        }
        p.conductor().pasteClip(2, track, before);
    }
    {
        // Scene chord linking: BL-1 and the lead share one progression; octave stays per clip.
        // The factory pad clip carries a linked chord track too (chordTrackArp).
        auto& c = p.conductor();
        const auto bassBefore = c.session().scenes[2].clips[1], leadBefore = c.session().scenes[2].clips[2];
        for (int track : {1, 2}) {
            auto a = c.session().scenes[2].clips[(size_t)track].arp;
            a.enabled = true; a.chords = true; a.chordLink = true; a.comp = track == 2; a.chordOctave = track == 1 ? 2 : 3;
            c.updateClipArp(2, track, a);
        }
        auto edit = c.session().scenes[2].clips[1].arp; edit.chordKey = 4; edit.chordBars = 2;
        c.updateClipArp(2, 1, edit);
        const auto& lead = c.session().scenes[2].clips[2].arp;
        check(lead.chordKey == 4 && lead.chordBars == 2 && lead.chordOctave == 3 && c.linkedChordTracks(2, 1) == std::vector<int>{2, 3},
              "linked chord tracks share key and length within the scene");
        for (int track : {2, 1}) {
            ed2->enterFocus(track, 2);
            auto* body = focusView.activeBodyComponent();
            if (auto* mode = findFxComponent<juce::TextButton>(*body, "ARP")) mode->onClick();
            if (auto* arp = findFxComponent<fui::ArpPanel>(*body)) {
                arp->syncFromModel();
                auto* link = findFxComponent<juce::Button>(*arp, "Link chord tracks");
                check(link && link->isVisible() && link->getToggleState(), "SQ chord track shows its scene link", track);
                for (auto* child : arp->getChildren()) if (child->isVisible())
                    check(!child->getBounds().isEmpty() && arp->getLocalBounds().contains(child->getBounds()), "SQ chord-track arp controls fit", track);
            }
            auto dir = juce::File::getCurrentWorkingDirectory().getChildFile("build/fx-visuals");
            focusView.resized(); // the app's visual timer applies the page height
            if (auto out = dir.getChildFile("sq4-arp-chords-track-" + juce::String(track) + ".png").createOutputStream()) {
                out->setPosition(0); out->truncate();
                juce::PNGImageFormat().writeImageToStream(ed2->createComponentSnapshot(ed2->getLocalBounds()), *out);
            }
            if (auto* arp = findFxComponent<fui::ArpPanel>(*body); arp && track == 2) {
                auto* browse = findFxComponent<juce::Button>(*arp, "Browse chord progressions");
                auto* browser = findFxComponent<fui::ProgressionBrowserView>(*arp);
                if (browse) browse->onClick();
                check(browse && browser && browser->isVisible(), "chord progression picker opens the browser");
                if (auto out = dir.getChildFile("sq4-progression-browser.png").createOutputStream()) {
                    out->setPosition(0); out->truncate();
                    juce::PNGImageFormat().writeImageToStream(ed2->createComponentSnapshot(ed2->getLocalBounds()), *out);
                }
                if (browser) browser->setVisible(false);
            }
        }
        {
            // Scene chord chip (web SceneChordChip): the scene browser writes every linked clip.
            ed2->exitFocus();
            auto& grid = ed2->grid();
            auto& overlay = ed2->getRack().getSceneChords();
            check(!grid.sceneChordsR(2).isEmpty(), "a scene with linked chord tracks shows the chords chip");
            bool chipless = true;
            for (int s = 0; s < (int)c.session().scenes.size(); ++s)
                if (c.sceneChordTracks(s).empty()) chipless = chipless && grid.sceneChordsR(s).isEmpty();
            check(chipless, "a scene without linked chord tracks shows no chip");
            grid.sceneChordsClick(2);
            auto& browser = overlay.getBrowser();
            check(overlay.isOpen() && overlay.scene() == 2 && browser.titleText
                  && browser.titleText().endsWith("3 LINKED TRACKS"), "the chip opens the scene progression browser");
            const int index = 5;
            browser.load(index);
            std::array<fable::ArpChord, fable::kMaxArpChords> want {}; int count = 0;
            const int bars = fable::progressionChords(fable::progressions()[(size_t)index], 4, want, count);
            bool all = true;
            for (int t : {1, 2, 3}) {
                const auto& a = c.session().scenes[2].clips[(size_t)t].arp;
                all = all && a.chordKey == 4 && a.chordBars == bars && a.chordCount == count
                    && fable::progressionIndex(a.chordList, a.chordCount, a.chordKey) == index;
            }
            check(all, "loading a scene progression writes every linked clip in the scene key");
            auto* keyBox = findFxComponent<juce::ComboBox>(browser, "Scene key");
            check(keyBox && keyBox->isVisible() && keyBox->getSelectedId() == 5, "the scene browser shows the scene KEY");
            if (keyBox) keyBox->setSelectedId(8, juce::sendNotificationSync);
            bool moved = true;
            for (int t : {1, 2, 3}) {
                const auto& a = c.session().scenes[2].clips[(size_t)t].arp;
                moved = moved && a.chordKey == 7 && a.chordList[0].root == (want[0].root + 3) % 12;
            }
            check(moved, "changing the scene key rotates the linked chord roots");
            ed2->setSize(ed2->getWidth(), ed2->getHeight());
            if (auto out = juce::File::getCurrentWorkingDirectory().getChildFile("build/fx-visuals/sq4-scene-chords.png").createOutputStream()) {
                out->setPosition(0); out->truncate();
                juce::PNGImageFormat().writeImageToStream(ed2->createComponentSnapshot(ed2->getLocalBounds()), *out);
            }
            overlay.close();
            // Undo rebuilds the conductor: re-fetch it.
            check(p.undo() && p.conductor().session().scenes[2].clips[2].arp.chordKey == 4,
                  "one undo restores the scene chords from before the browser opened");
        }
        p.conductor().pasteClip(2, 1, bassBefore); p.conductor().pasteClip(2, 2, leadBefore);
    }
    ed2->exitFocus();
    {
        // Master FX navigation must never leave Session view hidden or stuck,
        // and switching to an instrument must leave Master FX cleanly.
        ed2->header().onMasterFxToggle();
        check(ed2->header().isMasterFxOpen(), "master FX opens from session view");
        check(!ed2->grid().isVisible(), "session grid hides while master FX is open");
        check(!ed2->keyPressed(juce::KeyPress('a', juce::ModifierKeys::commandModifier, 0)),
              "session grid shortcuts do not run while master FX is open");
        ed2->enterFocus(1, 2);
        check(!ed2->header().isMasterFxOpen(), "switching to an instrument closes master FX");
        check(ed2->grid().isVisible() && ed2->deviceFocus().isVisible(),
              "focus launcher rail and device view are visible after leaving master FX");
        ed2->exitFocus();
        check(!ed2->header().isMasterFxOpen() && ed2->grid().isVisible() && !ed2->deviceFocus().isVisible(),
              "exiting focus restores full session view cleanly");
        ed2->header().onMasterFxToggle();
        check(ed2->keyPressed(juce::KeyPress(juce::KeyPress::escapeKey)),
              "Esc closes master FX");
        check(!ed2->header().isMasterFxOpen() && ed2->grid().isVisible(),
              "Esc from master FX restores session view");
    }

    delete ed;

    // ---- session JSON codec (web SessionDoc v:1 schema, SessionCodec.h) ----

    {
        fable::SessionData s = fable::factorySession();
        juce::String json = fable::sessionToJson(s);
        fable::SessionData r;
        check(fable::sessionFromJson(json, r), "sessionFromJson parses sessionToJson's own output");
        check(r.name == s.name && r.scenes.size() == 6, "round-tripped name + scene count");
        check(r.scenes[2].clips[0].bytes == s.scenes[2].clips[0].bytes,
              "round-tripped DRUMS/DROP A pattern bytes");
        check(r.tracks[0].color == 0xff4de8ffu, "round-tripped DRUMS track color");

        // schema spot-checks against the literal web format.
        auto v = juce::JSON::parse(json);
        check((int)v.getProperty("v", 0) == 1, "schema: v == 1");
        check(v.getProperty("quant", "").toString() == "1 BAR", "schema: quant is the string \"1 BAR\"");
        check(v.getProperty("scenes", juce::var())[0].getProperty("clips", juce::var())[1].isVoid(),
              "schema: INTRO/BASS is a null clip slot");

        // inline patch (web schema: { kind:"inline", data:{ params:{...} } } --
        // src/seq/devices.ts inlineParams, protocol.ts PatchDoc). Give track 2
        // (LEAD/WT1) an inline patch and assert the JSON nests params under
        // data, round-trips, and that a legacy JUCE-flat doc still loads.
        {
            fable::SessionData s2 = fable::factorySession();
            s2.tracks[2].patch.factory = false;
            s2.tracks[2].patch.params = { {"cutoff", 0.42f}, {"reso", 0.7f} };
            juce::String j2 = fable::sessionToJson(s2);

            // (a) the JSON literally carries data -> params as an object.
            auto pv = juce::JSON::parse(j2);
            auto patch2 = pv.getProperty("tracks", juce::var())[2].getProperty("patch", juce::var());
            check(patch2.getProperty("kind", "").toString() == "inline", "inline patch: kind is \"inline\"");
            auto data2 = patch2.getProperty("data", juce::var());
            check(data2.getDynamicObject() != nullptr, "inline patch: data is an object");
            auto params2 = data2.getProperty("params", juce::var());
            check(params2.getDynamicObject() != nullptr, "inline patch: data.params is a nested object (web schema)");
            check(std::abs((double)params2.getProperty("cutoff", -1.0) - 0.42) < 1e-4,
                  "inline patch: data.params.cutoff is the written value");

            // (b) round-trip restores the params map.
            fable::SessionData r2;
            check(fable::sessionFromJson(j2, r2), "inline patch round-trips");
            check(!r2.tracks[2].patch.factory, "inline patch stays inline on load");
            check(std::abs(r2.tracks[2].patch.params["cutoff"] - 0.42f) < 1e-4f &&
                  std::abs(r2.tracks[2].patch.params["reso"] - 0.7f) < 1e-4f,
                  "inline patch params map round-trips");

            // (c) a legacy JUCE-flat doc (params written directly into data,
            // pre-Finding-2) still parses into the same params map. Build the
            // flat form by flattening data.params -> data in the parsed tree
            // (robust to float formatting, unlike string surgery).
            {
                auto vflat = juce::JSON::parse(j2);
                auto* patchObj = vflat.getProperty("tracks", juce::var())[2]
                                     .getProperty("patch", juce::var()).getDynamicObject();
                check(patchObj != nullptr, "legacy-flat setup: found the inline patch object");
                auto paramsFlat = patchObj->getProperty("data").getProperty("params", juce::var());
                patchObj->setProperty("data", paramsFlat); // data == the flat params object
                juce::String jf = juce::JSON::toString(vflat);
                check(!jf.contains("\"params\""), "legacy-flat doc has no nested params key");

                fable::SessionData rf;
                check(fable::sessionFromJson(jf, rf), "legacy flat inline patch still parses");
                check(std::abs(rf.tracks[2].patch.params["cutoff"] - 0.42f) < 1e-4f &&
                      std::abs(rf.tracks[2].patch.params["reso"] - 0.7f) < 1e-4f,
                      "legacy flat inline patch yields the same params map");
            }
        }

        // Portable exports resolve invalid factory indices exactly like the
        // web/device path: any out-of-range index falls back to bank entry 0,
        // rather than accidentally embedding the final factory kit.
        {
            fable::SessionData invalidFactory = fable::factorySession();
            invalidFactory.tracks[0].patch.index = 1000000;
            const auto embedded = juce::JSON::parse(fable::sessionToJson(invalidFactory, true));
            const auto params = embedded.getProperty("tracks", juce::var())[0]
                                        .getProperty("patch", juce::var())
                                        .getProperty("data", juce::var())
                                        .getProperty("params", juce::var());
            const auto firstKitParams = fable::applyKit(fable::factoryKits()[0]);
            const auto& info = fable::drumParamInfo();
            bool fallsBackToFirst = params.getDynamicObject() != nullptr;
            for (size_t i = 0; fallsBackToFirst && i < firstKitParams.size(); ++i)
                if (std::abs((double)params.getProperty(juce::Identifier(info[i].pid), -999.0)
                             - firstKitParams[i]) > 1e-6)
                    fallsBackToFirst = false;
            check(fallsBackToFirst, "embedded out-of-range factory index falls back to first kit");
        }

        // rejects bad docs.
        fable::SessionData junk;
        check(!fable::sessionFromJson("{\"v\":2}", junk), "sessionFromJson rejects v != 1");
        check(!fable::sessionFromJson("not json", junk), "sessionFromJson rejects non-JSON");

        // cross-compat: a real web export (dumped via scripts/dump-session.ts,
        // byte-identical to what the web's saveSession persists) loads and
        // matches fable::factorySession() byte-for-byte — proving the two
        // factories AND codecs agree end-to-end.
        juce::File fixture = juce::File::getCurrentWorkingDirectory()
                                  .getChildFile("test/fixtures/web-session.json");
        if (!fixture.existsAsFile())
            fixture = juce::File(__FILE__).getSiblingFile("fixtures").getChildFile("web-session.json");
        check(fixture.existsAsFile(), "web-session.json fixture is present");
        fable::SessionData webSession;
        check(fable::sessionFromJson(fixture.loadFileAsString(), webSession),
              "sessionFromJson parses the web-exported fixture");
        check(webSession.tracks.size() == s.tracks.size() && webSession.scenes.size() == s.scenes.size(),
              "web fixture track/scene counts match fable::factorySession()");
        bool scenesMatch = webSession.scenes.size() == s.scenes.size();
        for (size_t sc = 0; scenesMatch && sc < webSession.scenes.size(); ++sc)
            for (size_t t = 0; t < webSession.scenes[sc].clips.size(); ++t)
                if (webSession.scenes[sc].hasClip[t] != s.scenes[sc].hasClip[t] ||
                    (s.scenes[sc].hasClip[t] &&
                     webSession.scenes[sc].clips[t].bytes != s.scenes[sc].clips[t].bytes))
                    scenesMatch = false;
        check(scenesMatch, "web fixture clip bytes match fable::factorySession() scene-by-scene, track-by-track");

        // The browser's SESSIONS → download payload (patches embedded,
        // pretty-printed) is what a user hands to this plugin's SESSION → LOAD
        // chooser, so parse the real bytes, not just the persisted form.
        // Regenerate with `npx tsx scripts/dump-session-file.ts`.
        juce::File download = fixture.getSiblingFile("web-session-download.json");
        check(download.existsAsFile(), "web-session-download.json fixture is present");
        fable::SessionData webDownload;
        check(fable::sessionFromJson(download.loadFileAsString(), webDownload),
              "sessionFromJson parses a session downloaded from the browser");
        bool downloadMatches = webDownload.scenes.size() == s.scenes.size()
                            && webDownload.tracks.size() == s.tracks.size();
        for (size_t sc = 0; downloadMatches && sc < webDownload.scenes.size(); ++sc)
            for (size_t t = 0; t < webDownload.scenes[sc].clips.size(); ++t)
                if (webDownload.scenes[sc].hasClip[t] != s.scenes[sc].hasClip[t] ||
                    (s.scenes[sc].hasClip[t] &&
                     webDownload.scenes[sc].clips[t].bytes != s.scenes[sc].clips[t].bytes))
                    downloadMatches = false;
        check(downloadMatches, "browser-downloaded session clip bytes match fable::factorySession()");
        bool patchesEmbedded = true;
        for (const auto& track : webDownload.tracks)
            if (track.patch.factory || track.patch.params.empty())
                patchesEmbedded = false;
        check(patchesEmbedded, "browser-downloaded session carries inline patches, not factory indices");
    }

    {
        juce::File fixture = juce::File::getCurrentWorkingDirectory()
                                 .getChildFile("test/fixtures/web-session-presets.json");
        if (!fixture.existsAsFile())
            fixture = juce::File(__FILE__).getSiblingFile("fixtures").getChildFile("web-session-presets.json");
        check(fixture.existsAsFile(), "web-session-presets.json fixture is present");
        const auto parsed = juce::JSON::parse(fixture.loadFileAsString());
        const auto* webPresets = parsed.getArray();
        const auto& native = fable::factorySessionLibrary();
        check(webPresets != nullptr && webPresets->size() == (int)native.size(),
              "fixture carries all presets");
        bool metaMatches = true, clipsMatch = true;
        for (int p = 0; webPresets != nullptr && p < webPresets->size(); ++p) {
            const auto& web = (*webPresets)[p];
            const auto& mine = native[(size_t)p];
            const auto webSession = web.getProperty("session", {});
            if (web.getProperty("name", "").toString() != juce::String(mine.name)
                || web.getProperty("family", "").toString() != juce::String(mine.family)
                || (int)web.getProperty("energy", -1) != mine.energy
                || std::abs((double)webSession.getProperty("bpm", 0.0) - mine.session.bpm) > 1e-9
                || std::abs((double)webSession.getProperty("swing", -1.0) - mine.session.swing) > 1e-9)
                metaMatches = false;
            const auto* tracks = webSession.getProperty("tracks", {}).getArray();
            if (tracks == nullptr || tracks->size() != (int)mine.session.tracks.size())
                metaMatches = false;
            for (int t = 0; tracks != nullptr && t < tracks->size()
                            && t < (int)mine.session.tracks.size(); ++t) {
                const auto& webTrack = (*tracks)[t];
                const auto& nativeTrack = mine.session.tracks[(size_t)t];
                const auto webPatch = webTrack.getProperty("patch", {});
                const bool factory = webPatch.getProperty("kind", "").toString() == "factory";
                if (factory != nativeTrack.patch.factory) metaMatches = false;
                if (!factory) {
                    const auto params = webPatch.getProperty("data", {}).getProperty("params", {});
                    const auto* object = params.getDynamicObject();
                    // Report the first difference so a parity break is easy to find.
                    static int reported = 0;
                    const auto miss = [&](const char* why, const std::string& id) {
                        if (reported++ < 40) std::printf("  fixture mismatch: %s track %d %s %s\n", mine.name.c_str(), t, why, id.c_str());
                        metaMatches = false;
                    };
                    for (const auto& [id, value] : nativeTrack.patch.params)
                        if (!params.hasProperty(juce::Identifier(id)))
                            miss("missing on web", id);
                        else if (std::abs((double)params.getProperty(juce::Identifier(id), 0) - value) > 1e-4)
                            miss("value", id + " web " + params.getProperty(juce::Identifier(id), 0).toString().toStdString() + " native " + std::to_string(value));
                    if (object == nullptr || object->getProperties().size() != (int)nativeTrack.patch.params.size())
                        miss("param count", std::to_string(object ? object->getProperties().size() : -1) + " web vs " + std::to_string(nativeTrack.patch.params.size()) + " native");
                }
                if ((int)webPatch.getProperty(factory ? "index" : "base", -1) != nativeTrack.patch.index
                    || std::abs((double)webTrack.getProperty("gain", -1.0) - (double)nativeTrack.gain) > 1e-6)
                    metaMatches = false;
            }
            const auto* scenes = webSession.getProperty("scenes", {}).getArray();
            if (scenes == nullptr || scenes->size() != (int)mine.session.scenes.size()) { clipsMatch = false; continue; }
            for (int s = 0; s < scenes->size(); ++s) {
                const auto* clips = (*scenes)[s].getProperty("clips", {}).getArray();
                for (int t = 0; clips != nullptr && t < clips->size(); ++t) {
                    const auto& webClip = (*clips)[t];
                    const bool webHas = !webClip.isVoid() && webClip.isObject();
                    if (webHas != mine.session.scenes[(size_t)s].hasClip[(size_t)t]) { clipsMatch = false; continue; }
                    if (!webHas) continue;
                    juce::MemoryOutputStream decoded;
                    juce::Base64::convertFromBase64(decoded, webClip.getProperty("pattern", "").toString());
                    const auto& nativeClip = mine.session.scenes[(size_t)s].clips[(size_t)t];
                    std::vector<fable::AutoLane> webLanes;
                    if (webClip.hasProperty("automation") && !fable::automationFromVar(webClip["automation"], webLanes, mine.session.tracks[(size_t)t].machine)) clipsMatch = false;
                    if (juce::JSON::toString(fable::automationToVar(webLanes)) != juce::JSON::toString(fable::automationToVar(nativeClip.automation))) clipsMatch = false;
                    // Chord-track arps (clipArp.ts chordTrackArp).
                    {
                        fable::ArpSettings webArp;
                        const bool webHasArp = webClip.hasProperty("arp");
                        if (webHasArp && !fable::arpFromVar(webClip["arp"], webArp, true)) clipsMatch = false;
                        if (webHasArp != nativeClip.hasArp
                            || (webHasArp && juce::JSON::toString(fable::arpToVar(webArp)) != juce::JSON::toString(fable::arpToVar(nativeClip.arp)))) {
                            std::printf("  fixture mismatch: %s scene %d track %d arp\n", mine.name.c_str(), s, t);
                            clipsMatch = false;
                        }
                    }
                    // POLY lanes and micro-timing (songs/grooves.ts, authored songs).
                    fable::ClipData webRhythm;
                    if (webClip.hasProperty("drumRhythm")
                        && !fable::drumRhythmFromVar(webClip["drumRhythm"], webRhythm, mine.session.tracks[(size_t)t].machine)) clipsMatch = false;
                    if (webRhythm.hasDrumRhythm != nativeClip.hasDrumRhythm
                        || juce::JSON::toString(fable::drumRhythmToVar(webRhythm)) != juce::JSON::toString(fable::drumRhythmToVar(nativeClip))) {
                        std::printf("  fixture mismatch: %s scene %d track %d drumRhythm\n", mine.name.c_str(), s, t);
                        clipsMatch = false;
                    }
                    const auto& nativeBytes = nativeClip.bytes;
                    if (decoded.getDataSize() != nativeBytes.size()
                        || std::memcmp(decoded.getData(), nativeBytes.data(), nativeBytes.size()) != 0)
                        clipsMatch = false;
                    if (webClip.getProperty("name", "").toString()
                            != juce::String(mine.session.scenes[(size_t)s].clips[(size_t)t].name))
                        clipsMatch = false;
                }
            }
        }
        check(metaMatches, "session-preset metadata matches the web generator");
        check(clipsMatch, "all preset sessions match the web source byte-for-byte");
    }

    // ---- LOAD/SAVE UI test handles (SeqHeader::loadClick/saveClick apply the
    // FileChooser result via applySessionJson/currentSessionJson underneath;
    // tested directly here without opening a real OS dialog) ----

    {
        SeqAudioProcessor p2;
        p2.prepareToPlay(48000.0, 128);
        p2.applySessionJson(fable::sessionToJson(fable::factorySession()));
        juce::String json = p2.currentSessionJson();
        check(json.isNotEmpty(), "currentSessionJson returns the live session as JSON");

        fable::SessionData parsed;
        check(fable::sessionFromJson(json, parsed), "currentSessionJson's output round-trips through sessionFromJson");

        juce::String mutated = json.replace("\"NEON TALE\"", "\"RENAMED\"");
        check(p2.applySessionJson(mutated), "applySessionJson accepts a valid mutated doc");
        check(p2.conductor().session().name == "RENAMED", "applySessionJson replaces the live session");

        check(!p2.applySessionJson("not json"), "applySessionJson rejects garbage and returns false");
        check(p2.conductor().session().name == "RENAMED", "a rejected applySessionJson leaves the session untouched");
    }

    // ---- editing undo substrate (pushUndoSnapshot/undo/redo/clearHistory
    // over currentSessionJson/applySessionJson; editing-concept decision 2) ----
    {
        std::printf("\n== editing undo substrate ==\n");
        SeqAudioProcessor p2;
        p2.prepareToPlay(48000.0, 128);
        p2.applySessionJson(fable::sessionToJson(fable::factorySession()));
        check(!p2.canUndo() && !p2.canRedo(), "fresh processor has no edit history");
        check(!p2.undo() && !p2.redo(), "undo/redo on an empty history are no-ops");

        // one snapshot per gesture, BEFORE the verb, then delete a clip
        p2.pushUndoSnapshot();
        check(p2.conductor().deleteClip(2, 0), "deleteClip clears the DROP A drum cell");
        check(!p2.conductor().session().scenes[2].hasClip[0], "cell is empty after delete");
        check(p2.canUndo(), "the gesture left one undo entry");

        check(p2.undo(), "undo applies the pre-delete snapshot");
        check(p2.conductor().session().scenes[2].hasClip[0], "undo restores the deleted clip");
        check(p2.conductor().session().scenes[2].clips[0].bytes
                  == fable::factorySession().scenes[2].clips[0].bytes,
              "restored clip is byte-identical to the factory clip");
        check(p2.canRedo(), "undo leaves a redo entry");

        check(p2.redo(), "redo re-applies the delete");
        check(!p2.conductor().session().scenes[2].hasClip[0], "redo re-deletes the clip");
        check(p2.undo(), "undo after redo restores again");

        // an external session load clears the whole history (after the final
        // undo the surviving entry sits on the redo branch)
        check(p2.canRedo(), "history is non-empty before the external load");
        check(p2.applySessionJson(p2.currentSessionJson()), "external load applies");
        check(!p2.canUndo() && !p2.canRedo(), "applySessionJson clears the edit history");
        check(!p2.undo(), "undo after a session load is a no-op");
        renderRms(p2, buf, 4); // must not crash after the rebuilds
    }

    // ---- grid editing UI: selection rectangle, keyboard verbs, clipboard,
    // drag-and-drop drop verb (editing-concept decisions 4-5, 7) ----
    {
        std::printf("\n== grid editing: selection + verbs + dnd ==\n");
        SeqAudioProcessor p6;
        p6.prepareToPlay(48000.0, 128);
        std::unique_ptr<juce::AudioProcessorEditor> ed6(p6.createEditor());
        auto* se = dynamic_cast<SeqEditor*>(ed6.get());
        check(se != nullptr, "grid-editing editor is a SeqEditor");
        auto& g6 = se->grid();
        auto sess = [&]() -> const fable::SessionData& { return p6.conductor().session(); };

        // -- selection rectangle (anchor/head)
        check(!g6.hasSelection(), "grid starts with no selection");
        g6.selectCell(2, 0);
        check(g6.cellSelected(2, 0) && !g6.cellSelected(2, 1), "selectCell anchors a single cell");
        g6.extendSelection(3, 1);
        check(g6.cellSelected(2, 0) && g6.cellSelected(2, 1) && g6.cellSelected(3, 1)
                  && !g6.cellSelected(4, 0),
              "extendSelection spans the anchor/head rectangle");

        // -- keyboard nav routed through SeqEditor::keyPressed (session mode)
        check(se->keyPressed(juce::KeyPress(juce::KeyPress::downKey)),
              "down-arrow is claimed in session mode");
        check(g6.cellSelected(4, 1) && !g6.cellSelected(2, 0),
              "plain arrow collapses the rect and moves from the head");
        check(se->keyPressed(juce::KeyPress(juce::KeyPress::upKey,
                                            juce::ModifierKeys::shiftModifier, 0)),
              "shift-arrow is claimed");
        check(g6.cellSelected(3, 1) && g6.cellSelected(4, 1), "shift-arrow extends the rect");
        check(se->keyPressed(juce::KeyPress('a', juce::ModifierKeys::commandModifier, 'a')),
              "cmd-A is claimed");
        check(g6.cellSelected(0, 0) && g6.cellSelected(5, 3), "cmd-A selects the whole grid");
        check(se->keyPressed(juce::KeyPress(juce::KeyPress::escapeKey)),
              "escape is claimed while a selection exists");
        check(!g6.hasSelection(), "escape clears the selection");

        // -- copy / paste within the drum column (scene 2 filled, scene 4 empty)
        const auto kitA = sess().scenes[2].clips[0].bytes;
        g6.selectCell(2, 0);
        check(g6.selCopy(), "selCopy serialises the selected drum cell");
        check(!sess().scenes[4].hasClip[0], "BREAK/DRUMS starts empty");
        g6.selectCell(4, 0);
        check(g6.selPaste(), "selPaste fills the empty same-machine cell");
        check(sess().scenes[4].hasClip[0] && sess().scenes[4].clips[0].bytes == kitA,
              "pasted clip is byte-identical to the copied one");
        check(p6.canUndo(), "paste pushed exactly one undo snapshot");
        check(se->keyPressed(juce::KeyPress('z', juce::ModifierKeys::commandModifier, 'z')),
              "cmd-Z is claimed");
        check(!sess().scenes[4].hasClip[0], "cmd-Z undoes the paste");
        check(se->keyPressed(juce::KeyPress('z',
                  juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier, 'z')),
              "shift-cmd-Z is claimed");
        check(sess().scenes[4].hasClip[0], "shift-cmd-Z redoes the paste");
        p6.undo();

        // -- machine-mismatched paste is rejected wholesale
        g6.selectCell(0, 1); // INTRO/BASS: empty BL1 cell, clipboard holds a DR1 payload
        check(!g6.selPaste(), "DR1 payload onto the BL1 column is rejected");
        check(!sess().scenes[0].hasClip[1], "mismatched paste leaves the cell empty");
        check(!p6.canUndo(), "a rejected paste pushes no undo snapshot");

        // -- cut = copy + clear, one snapshot each for cut and the later paste
        g6.selectCell(2, 0);
        check(g6.selCut(), "selCut copies then clears the source");
        check(!sess().scenes[2].hasClip[0], "cut clears DROP A / DRUMS");
        g6.selectCell(4, 0);
        check(g6.selPaste(), "cut payload pastes elsewhere in the column");
        check(sess().scenes[4].clips[0].bytes == kitA, "cut+paste moves the exact bytes");
        p6.undo(); p6.undo();
        check(sess().scenes[2].hasClip[0] && !sess().scenes[4].hasClip[0],
              "two undos restore the pre-cut grid");

        // -- multi-cell delete is ONE gesture / ONE snapshot
        g6.selectCell(2, 0);
        g6.extendSelection(2, 3);
        check(g6.selDelete(), "selDelete clears the filled cells in the rect");
        bool anyLeft = false;
        for (int t = 0; t < 4; ++t) if (sess().scenes[2].hasClip[(size_t)t]) anyLeft = true;
        check(!anyLeft, "all four DROP A cells cleared");
        check(p6.undo() && sess().scenes[2].hasClip[0] && sess().scenes[2].hasClip[3],
              "a single undo restores the whole multi-cell delete");

        // hover handle exists and is inert on state (visual-parity spec §4)
        g6.hoverCell(0, 0);
        g6.hoverCell(-1, -1);
        check(true, "grid hover handles callable headless");

        // -- duplicate = paste one scene down (DROP A row -> DROP B row)
        const auto dropB0 = sess().scenes[3].clips[0].bytes;
        g6.selectCell(2, 0);
        g6.extendSelection(2, 3);
        check(g6.selDuplicate(), "selDuplicate pastes one scene down");
        check(sess().scenes[3].clips[0].bytes == sess().scenes[2].clips[0].bytes,
              "DROP B now carries DROP A's drums");
        check(p6.undo(), "duplicate is one undo step");
        check(sess().scenes[3].clips[0].bytes == dropB0, "undo restores DROP B's own drums");

        // -- multi-cell rect copy/paste anchored top-left, per-column machines
        g6.selectCell(2, 0);
        g6.extendSelection(2, 1); // DRUMS + BASS of DROP A
        check(g6.selCopy(), "rect copy captures a two-machine rectangle");
        g6.selectCell(4, 0);      // BREAK: DRUMS empty, BASS filled (overwrite allowed)
        check(g6.selPaste(), "rect paste lands anchored at the selection top-left");
        check(sess().scenes[4].clips[0].bytes == sess().scenes[2].clips[0].bytes
                  && sess().scenes[4].clips[1].bytes == sess().scenes[2].clips[1].bytes,
              "both columns pasted into their matching machines");
        p6.undo();
        g6.selectCell(4, 1);      // shifted one column: DR1->BL1, BL1->WT1 — all skip
        check(!g6.selPaste(), "a wholly machine-mismatched rect paste is rejected");

        // -- drag-and-drop drop verb (block move/copy)
        g6.clearSelection();
        check(g6.dropCells(2, 0, 4, 0, false), "dropCells moves the grabbed cell");
        check(!sess().scenes[2].hasClip[0], "move clears the source");
        check(sess().scenes[4].clips[0].bytes == kitA, "move lands the exact bytes");
        check(g6.cellSelected(4, 0), "selection follows the dropped block");
        check(p6.undo(), "a drop is one undo step");
        g6.clearSelection();
        check(g6.dropCells(2, 0, 4, 0, true), "dropCells copies with copy=true (Alt)");
        check(sess().scenes[2].hasClip[0] && sess().scenes[4].clips[0].bytes == kitA,
              "copy keeps the source and fills the target");
        p6.undo();
        check(!g6.dropCells(2, 0, 2, 1, false), "a cross-machine drop target is rejected");
        check(!g6.dropCells(4, 0, 2, 0, false), "dragging an empty cell is rejected");
        check(!g6.dropCells(2, 0, 2, 0, false), "a self-drop is a no-op");

        // -- focus-mode keys keep their existing meanings
        se->enterFocus(0, 2);
        check(se->keyPressed(juce::KeyPress(juce::KeyPress::downKey)),
              "down-arrow still claimed in focus mode");
        check(se->focus() == std::make_pair(0, 3), "focus-mode down-arrow moves the scene, not the selection");
        check(se->keyPressed(juce::KeyPress(juce::KeyPress::escapeKey)), "escape claimed in focus mode");
        check(se->focus() == std::make_pair(-1, -1), "escape still exits focus mode");
    }

    // ---- layout guard: this processor hardcodes a 4-track {DR1,BL1,WT1,WT1}
    // rig; a schema-valid doc that doesn't match it (fewer tracks, or a
    // swapped machine) must be rejected by applySessionJson (and by
    // extension setStateInformation's SESSION path, which funnels through
    // it) rather than reaching the index-based engine routing with a
    // mismatched track. ----
    {
        std::printf("\n== session layout guard ==\n");

        // A 3-track doc: schema-valid (validateSession only checks internal
        // consistency, not track count), but not the fixed rig.
        auto threeTrack = [] {
            fable::SessionData s = fable::factorySession();
            s.tracks.resize(3);
            for (auto& sc : s.scenes) {
                sc.clips.resize(3);
                sc.hasClip.resize(3);
                sc.pass.erase(std::remove_if(sc.pass.begin(), sc.pass.end(),
                                              [](int t) { return t >= 3; }),
                              sc.pass.end());
            }
            return s;
        }();
        check(fable::validateSession(threeTrack).empty(),
              "3-track doc is schema-valid (sanity check on the test fixture itself)");

        // A 4-track doc with track 0 swapped DR1 -> BL1 (byte-matched to the
        // new machine so it stays schema-valid).
        auto swappedMachine = [] {
            fable::SessionData s = fable::factorySession();
            s.tracks[0].machine = fable::Machine::BL1;
            for (auto& sc : s.scenes)
                if (sc.hasClip[0])
                    sc.clips[0].bytes = fable::sqEmptyClip(fable::Machine::BL1, sc.clips[0].bars);
            return s;
        }();
        check(fable::validateSession(swappedMachine).empty(),
              "track-0-swapped doc is schema-valid (sanity check on the test fixture itself)");

        SeqAudioProcessor p3;
        p3.prepareToPlay(48000.0, 128);
        juce::String nameBefore = p3.conductor().session().name;

        check(!p3.applySessionJson(fable::sessionToJson(threeTrack)),
              "applySessionJson rejects a schema-valid 3-track doc");
        check(p3.conductor().session().name == nameBefore,
              "rejected 3-track doc leaves the current session in place");
        renderRms(p3, buf, 4); // must not crash

        check(!p3.applySessionJson(fable::sessionToJson(swappedMachine)),
              "applySessionJson rejects a schema-valid doc with track 0 = BL1");
        check(p3.conductor().session().name == nameBefore,
              "rejected swapped-machine doc leaves the current session in place");
        renderRms(p3, buf, 4); // must not crash

        // Same rejection, through setStateInformation's SESSION-doc path (the
        // DAW state-load entry point, distinct from the LOAD button's direct
        // applySessionJson call) -- build a real state blob, then swap only
        // its embedded session JSON for the layout-violating doc.
        juce::MemoryBlock validState;
        p3.getStateInformation(validState);
        auto xml = juce::AudioProcessor::getXmlFromBinary(validState.getData(), (int)validState.getSize());
        check(xml != nullptr, "processor state serialises to XML for the setStateInformation test");
        auto root = juce::ValueTree::fromXml(*xml);
        auto sess = root.getChildWithName("SESSION");
        check(sess.isValid(), "state XML carries a SESSION child");
        sess.setProperty("doc", fable::sessionToJson(threeTrack), nullptr);
        auto badXml = root.createXml();
        juce::MemoryBlock badState;
        juce::AudioProcessor::copyXmlToBinary(*badXml, badState);

        p3.setStateInformation(badState.getData(), (int)badState.getSize());
        check(p3.conductor().session().name == nameBefore,
              "setStateInformation rejects a layout-violating SESSION doc, current session retained");
        renderRms(p3, buf, 4); // must not crash
        check(p3.getName() == "FableSynth SQ-4", "processor alive after the layout-guard rejection");
    }

    // ---- Finding 3: a session swap invalidates in-flight acks. Launch scene 2
    // (live), then applySessionJson a fresh session while clipstart acks are
    // still queued (not yet drained). After the swap + drain, no track may be
    // owned -- a stale pre-swap Start ack must not reach the new conductor and
    // install a false owner (the acks name scene 2, which onClipStart would make
    // the owner). Draining the FIFO at the swap alone can't close this: the acks
    // were already queued by earlier blocks; the generation tag is what discards
    // them. The generation now advances via an ordered K::Reset command (not a
    // raced cmdGen_.load on the audio thread — Finding 2), so an ack stamped by
    // the old session before the Reset drains keeps the old generation and is
    // dropped. The swap itself keeps the transport rolling (the previously
    // owned scene relaunches on the new conductor), so ownership returns — but
    // only via a real launch + Start ack round-trip on the NEW generation. ----
    {
        std::printf("\n== stale-ack invalidation across a session swap ==\n");
        SeqAudioProcessor p4;
        p4.prepareToPlay(48000.0, 128);
        // Same pin as the main processor: the silence window below is sized for
        // the NEON TALE base's decay tails, not the ambient boot preset's.
        p4.applySessionJson(fable::sessionToJson(fable::factorySession()));
        juce::AudioBuffer<float> b4(2, 128);

        p4.conductor().launchScene(2);   // DROP A: all four tracks
        renderRms(p4, b4, 800);          // arm + fire across the bar boundary...
        // ...but DON'T drainAcks: the four clipstart acks sit queued in the FIFO
        // while we swap the session out from under them (a LOAD landing mid-flight).
        juce::String fresh = p4.currentSessionJson();
        check(p4.applySessionJson(fresh), "applySessionJson accepts the fresh session mid-flight");
        p4.drainAcks();                  // the queued pre-swap acks reach the drain here
        // Check immediately, before any render processes the swap's stop
        // commands: at this instant no Stop ack has been produced yet, so a
        // stale Start ack that slipped through would show as a false owner
        // (scene 2) right now. (Without the generation guard this fails: the
        // four gen-0 Start acks flip owner_[t] to the scene they name on the new
        // conductor. The swap's own stops would later scrub it, which is why
        // the guard -- not drain-at-swap -- is what closes the window.)
        bool anyOwned = false;
        for (int t = 0; t < 4; ++t)
            if (p4.conductor().ownerOf(t) != -2) anyOwned = true;
        check(!anyOwned, "no false owner from a stale ack immediately after the swap + drain");

        // Then let the swap's stops land and its relaunch fire: a swap while
        // the transport rolls keeps the sequence running, so every track comes
        // back owned by scene 2 — legitimately this time, through a fresh
        // launch whose Start ack carries the new generation.
        renderRms(p4, b4, 1200);
        p4.drainAcks();
        bool allReowned = true;
        for (int t = 0; t < 4; ++t)
            if (p4.conductor().ownerOf(t) != 2) allReowned = false;
        check(allReowned, "relaunch re-owns scene 2 after the swap settles");
        check(renderRms(p4, b4, 400) > 1e-4, "audio keeps playing across the swap");
    }

    // ---- Finding 4: an over-large host buffer is processed in prepared-size
    // sub-blocks (no setSize on the audio thread). Prepare at 128, then drive
    // the processor with 1024-sample buffers and a live scene: audio stays
    // finite (asserted in renderRms) and audible, the step readout advances
    // across the run (per-chunk frame accounting + ClipHost catch-up, also
    // exercising Finding 1's swap), and currentFrame advances by the full
    // block. One 1024-sample block is < one step at 122 bpm, so step advance
    // is checked across several blocks. ----
    {
        std::printf("\n== over-large host buffer (chunked render) ==\n");
        SeqAudioProcessor p5;
        p5.prepareToPlay(48000.0, 128);              // prepared block = 128
        p5.conductor().launchScene(2);               // DROP A
        juce::AudioBuffer<float> big(2, 1024);

        renderRms(p5, big, 200);                     // past the bar boundary, 1024-sample blocks
        p5.drainAcks();
        check(p5.conductor().ownerOf(0) == 2, "scene live under 1024-sample blocks (prepared at 128)",
              p5.conductor().ownerOf(0));

        const int stepBefore = p5.trackStep[0].load();
        const double bigRms = renderRms(p5, big, 20); // finite asserted inside; spans ~3.5 steps
        check(bigRms > 1e-5, "1024-sample blocks produce audio (chunked render)", bigRms);
        check(p5.trackStep[0].load() != stepBefore, "step readout advances across 1024-sample blocks",
              p5.trackStep[0].load());

        const double frameBeforeLargeBlock = p5.currentFrame.load();
        renderRms(p5, big, 1);
        check(std::abs(p5.currentFrame.load() - (frameBeforeLargeBlock + 1024)) < 1e-6,
              "currentFrame advances by the full over-large block", p5.currentFrame.load());
    }

    // Agent boundary: complete metadata, transactional validation, real hosted
    // DSP delivery, persistence, undo, and editor mirror synchronization.
    {
        std::printf("\n== agent parameter boundary ==\n");
        SeqAudioProcessor p;
        auto& agent = p.getAgent();
        // Every control; editor data (ParamInfo::hidden, the drawn LFO points) is left out.
        const size_t wtControls = (size_t)std::count_if(fable::paramInfo().begin(), fable::paramInfo().end(),
                                                        [](const fable::ParamInfo& d) { return !d.hidden; });
        check(agent.snapshot().parameters.size() == fable::seqParamInfo().size()
                  + fable::drumParamInfo().size() + fable::bassParamInfo().size()
                  + 2 * wtControls, "agent discovers every SQ and hosted parameter before prepare");
        check(wtControls + 4 * (1 + 3 * fable::LFO_MAX_POINTS) == fable::paramInfo().size(),
              "the hidden WT-1 params are the drawn LFO shape data", (double)wtControls);
        const auto references = agent.snapshot().references;
        const auto catalog = codeact::get(references, "presetCatalog");
        const auto techniqueLibrary = codeact::get(references, "techniqueLibrary");
        check(static_cast<bool>(codeact::get(references, "available"))
                  && static_cast<bool>(codeact::get(catalog, "readOnly"))
                  && codeact::get(catalog, "entries").size() == (int)fable::factorySessionLibrary().size()
                  && static_cast<bool>(codeact::get(techniqueLibrary, "readOnly"))
                  && codeact::get(techniqueLibrary, "entries").size() > 0,
              "agent exposes full read-only SQ-4 preset and sound-design orientation catalogs");
        p.prepareToPlay(48000, 256);
        juce::AudioBuffer<float> audio(2, 256);
        juce::MidiBuffer midi;
        p.processBlock(audio, midi); p.drainAcks();
        const auto before = agent.capture();
        const auto oldSession = p.currentSessionJson();
        std::vector<codeact::Change> changes;
        const std::vector<std::pair<juce::String, double>> requested {
            { "master", 0.53 }, { "bpm", 131 }, { "vol1", 0.61 }, { "quant", 2 },
            { "track0.pad15.flt.cut", 1440 }, { "track1.flt.cut", 420 },
            { "track2.filter.cutoff", 1700 }, { "track3.filter.cutoff", 2300 }
        };
        for (const auto& request : requested) {
            const auto found = std::find_if(before.snapshot.parameters.begin(), before.snapshot.parameters.end(),
                [&](const auto& parameter) { return parameter.id == request.first; });
            check(found != before.snapshot.parameters.end(), "agent qualified parameter exists");
            if (found != before.snapshot.parameters.end()) changes.push_back({ found->id, found->value, request.second });
        }
        juce::String error;
        auto invalid = changes;
        invalid.push_back({ "track3.missing", 0, 0 });
        check(!agent.applyProposal(before, invalid, error), "invalid hosted proposal rejected");
        check(agent.capture().document == before.document, "invalid hosted batch leaves entire document unchanged");
        p.conductor().launchScene(0);
        check(!agent.applyProposal(before, changes, error), "tempo transaction rejects live or queued clips");
        check(agent.capture().document == before.document, "tempo guard leaves entire batch unapplied");
        p.conductor().stopTransport();
        p.processBlock(audio, midi); p.drainAcks();
        check(agent.applyProposal(before, changes, error), "agent applies surface plus four hosted instruments");
        if (error.isNotEmpty()) std::fprintf(stderr, "agent apply: %s\n", error.toRawUTF8());
        check(!agent.applyProposal(before, changes, error), "agent rejects stale full-session proposal");
        p.processBlock(audio, midi); p.drainAcks();
        check(p.conductor().quant() == fable::Quant::Off, "agent quant reaches conductor");
        check(std::abs(p.conductor().session().bpm - 131) < 1e-6, "agent BPM reaches conductor");
        auto expectedSession = p.conductor().session();
        fable::SessionData originalSession;
        check(fable::sessionFromJson(oldSession, originalSession), "decode agent original session");
        for (int track = 0; track < 4; ++track) {
            const auto values = p.trackParameterValues(track);
            const auto dsp = p.debugTrackParams(track);
            auto compare = [&](const auto& catalog) {
                bool equal = true;
                for (const auto& d : catalog)
                    equal = equal && std::abs(dsp[(size_t)d.id] - values.at(d.pid)) < 1e-5;
                check(equal, "agent complete hosted patch reaches real DSP");
            };
            if (track == 0) compare(fable::drumParamInfo());
            else if (track == 1) compare(fable::bassParamInfo());
            else compare(fable::paramInfo());
            check(!expectedSession.tracks[(size_t)track].patch.factory, "agent writes portable inline patch");
            check(expectedSession.tracks[(size_t)track].patch.index == originalSession.tracks[(size_t)track].patch.index,
                  "agent retains patch base identity");
            expectedSession.tracks[(size_t)track].patch = originalSession.tracks[(size_t)track].patch;
        }
        expectedSession.bpm = originalSession.bpm;
        expectedSession.quant = originalSession.quant;
        expectedSession.tracks[1].gain = originalSession.tracks[1].gain;
        check(fable::sessionToJson(expectedSession) == fable::sessionToJson(originalSession),
              "agent retains every unrelated scene, note, and session field");
        // Parameters absent from the proposal are preserved in every patch.
        const auto after = agent.snapshot();
        bool unchanged = true;
        for (std::size_t i = 0; i < before.snapshot.parameters.size(); ++i) {
            const auto& parameter = before.snapshot.parameters[i];
            const auto changed = std::find_if(changes.begin(), changes.end(),
                [&](const auto& change) { return change.id == parameter.id; });
            if (changed == changes.end()) unchanged = unchanged && after.parameters[i].value == parameter.value;
        }
        check(unchanged, "agent retains each unmodified parameter");
        juce::MemoryBlock persisted;
        p.getStateInformation(persisted);
        SeqAudioProcessor restored;
        restored.setStateInformation(persisted.getData(), (int)persisted.getSize());
        check(restored.currentSessionJson() == p.currentSessionJson(), "agent hosted changes round-trip plugin state");
        fable::SessionData restoredDocument;
        check(fable::sessionFromJson(restored.currentSessionJson(), restoredDocument), "decode persisted agent patches");
        for (int track = 0; track < 4; ++track)
            check(restoredDocument.tracks[(size_t)track].patch.index == originalSession.tracks[(size_t)track].patch.index,
                  "agent patch base survives plugin state reload", track);
        check(restored.apvts.getRawParameterValue("master")->load() == p.apvts.getRawParameterValue("master")->load(),
              "agent master round-trips plugin state");
        check(p.undo(), "agent transaction participates in SQ undo");
        check(p.currentSessionJson() == oldSession, "agent undo restores full prior session");
        check(std::abs(p.apvts.getRawParameterValue("bpm")->load() - originalSession.bpm) < 1e-5,
              "agent undo restores host/UI tempo");
        check(std::abs(p.apvts.getRawParameterValue("vol1")->load() - originalSession.tracks[1].gain) < 1e-5,
              "agent undo restores host/UI mixer");
        check(p.apvts.getRawParameterValue("quant")->load() == static_cast<float>(originalSession.quant),
              "agent undo restores host/UI quantization");
        p.processBlock(audio, midi); p.drainAcks();

        fui::HostedWtModel hosted(p, 2);
        auto* control = hosted.parameters().parameter("filter.cutoff");
        control->setValueNotifyingHost(control->convertTo0to1(950));
        auto external = p.trackParameterValues(2);
        external["filter.cutoff"] = 1800;
        p.setTrackInlineParams(2, external);
        hosted.flushPendingPatch();
        check(p.trackParameterValues(2).at("filter.cutoff") == 1800,
              "dirty hosted mirror cannot revert external agent patch");
        check(std::abs(control->convertFrom0to1(control->getValue()) - 1800) < 0.01,
              "dirty hosted control refreshes external patch");
        external["filter.cutoff"] = 2100;
        p.setTrackInlineParams(2, external);
        hosted.flushPendingPatch();
        check(std::abs(control->convertFrom0to1(control->getValue()) - 2100) < 0.01,
              "clean hosted control refreshes external patch");
        auto checkHostedMirror = [&](auto& model, int track, const juce::String& id) {
            auto* parameter = model.parameters().parameter(id);
            parameter->setValueNotifyingHost(parameter->convertTo0to1(950));
            auto patch = p.trackParameterValues(track);
            patch[id.toStdString()] = 1800;
            p.setTrackInlineParams(track, patch);
            model.flushPendingPatch();
            check(p.trackParameterValues(track).at(id.toStdString()) == 1800,
                  "DR/BL dirty hosted mirror cannot revert external patch", track);
            check(std::abs(parameter->convertFrom0to1(parameter->getValue()) - 1800) < 0.01,
                  "DR/BL dirty hosted control refreshes external patch", track);
            patch[id.toStdString()] = 2100;
            p.setTrackInlineParams(track, patch);
            model.flushPendingPatch();
            check(std::abs(parameter->convertFrom0to1(parameter->getValue()) - 2100) < 0.01,
                  "DR/BL clean hosted control refreshes external patch", track);
        };
        fui::HostedDrumModel drumModel(p);
        checkHostedMirror(drumModel, 0, "pad15.flt.cut");
        {   // the preset browsers are available inside SQ-4 focus mode
            DrumDeviceBody hostedBody(drumModel);
            check(hostedBody.selBarView().browseVisible(), "SQ-4 hosted DR-1 pad bar shows BROWSE");
        }
        fui::HostedBassModel bassModel(p);
        checkHostedMirror(bassModel, 1, "flt.cut");

        fable::AgentPanel panel(agent);
        panel.setBounds(0, 0, 650, 530);
        juce::TextEditor* keyEntry = nullptr;
        for (auto* child : panel.getChildren())
            if (auto* entry = dynamic_cast<juce::TextEditor*>(child))
                if (entry->getName() == "OpenRouter API key") keyEntry = entry;
        check(keyEntry && keyEntry->getPasswordCharacter() != 0 && keyEntry->getText().isEmpty(),
              "plugin key entry is masked and never prefills a configured credential");
        const auto screenshot = panel.createComponentSnapshot(panel.getLocalBounds());
        check(screenshot.isValid() && screenshot.getWidth() == 650 && screenshot.getHeight() == 530,
              "agent panel renders without an editor or desktop peer");
        const auto imageDirectory = juce::File::getCurrentWorkingDirectory().getChildFile("build/agent-visuals");
        imageDirectory.createDirectory();
        auto imageOutput = imageDirectory.getChildFile("sq4-agent-panel.png").createOutputStream();
        check(imageOutput != nullptr, "agent panel snapshot output opens");
        if (imageOutput) {
            imageOutput->setPosition(0); imageOutput->truncate();
            check(juce::PNGImageFormat().writeImageToStream(screenshot, *imageOutput),
                  "agent panel snapshot PNG written");
        }
    }

    {
        std::printf("\n== agent audio and meter observations ==\n");
        SeqAudioProcessor measuredProcessor;
        auto& agent = measuredProcessor.getAgent();
        check(!static_cast<bool>(codeact::get(agent.snapshot().audio, "available")),
              "SQ audio is unavailable before processing");
        measuredProcessor.prepareToPlay(48000, 128);
        while (measuredProcessor.conductor().quant() != fable::Quant::Off)
            measuredProcessor.conductor().cycleQuant(1);
        measuredProcessor.conductor().launchScene(2);
        juce::AudioBuffer<float> output(2, 128);
        juce::MidiBuffer midi;
        double energy = 0, peak = 0;
        int measuredFrames = 0;
        for (int block = 0; block < 38; ++block) {
            output.clear();
            measuredProcessor.processBlock(output, midi);
            measuredProcessor.drainAcks();
            for (int frame = 0; frame < output.getNumSamples() && measuredFrames < 4800; ++frame, ++measuredFrames)
                for (int channel = 0; channel < 2; ++channel) {
                    const auto sample = output.getSample(channel, frame);
                    energy += static_cast<double>(sample) * sample;
                    peak = std::max(peak, std::abs(static_cast<double>(sample)));
                }
        }
        const auto captured = agent.capture();
        const auto audio = captured.snapshot.audio;
        const auto combined = codeact::get(audio, "combined");
        const auto rms = static_cast<double>(codeact::get(combined, "rmsLinear"));
        check(static_cast<bool>(codeact::get(audio, "available")) && std::isfinite(rms) && rms > 1.0e-8,
              "SQ scene produces a finite nonzero output measurement", rms);
        check(std::abs(rms - std::sqrt(energy / (4800 * 2))) < 1.0e-6,
              "SQ meter RMS matches exact post-master-limiter output", rms);
        check(std::abs(static_cast<double>(codeact::get(combined, "samplePeakLinear")) - peak) < 1.0e-6,
              "SQ meter sample peak matches exact post-master-limiter output", peak);
        check(codeact::get(captured.snapshot.meters, "tracks").size() == 4,
              "SQ exposes four post-fader track meters");
        check(codeact::get(captured.snapshot.meters, "fx").size() == fable::DR_NPADS + 3,
              "SQ exposes all drum-pad and hosted instrument FX taps");
        check(static_cast<double>(codeact::get(audio, "nonFiniteSampleCount")) == 0,
              "SQ normal render has no non-finite samples");
        for (int block = 0; block < 40; ++block) {
            measuredProcessor.processBlock(output, midi);
            measuredProcessor.drainAcks();
        }
        check(static_cast<double>(codeact::get(agent.snapshot().audio, "serial"))
                  > static_cast<double>(codeact::get(audio, "serial")), "SQ output measurement advances with audio");
        const auto master = std::find_if(captured.snapshot.parameters.begin(), captured.snapshot.parameters.end(),
                                        [](const auto& parameter) { return parameter.id == "master"; });
        juce::String error;
        check(master != captured.snapshot.parameters.end()
                  && agent.applyProposal(captured, {{"master", master->value, 0.71}}, error),
              "evolving audio telemetry does not stale a parameter proposal");
        measuredProcessor.releaseResources();
        check(!static_cast<bool>(codeact::get(agent.snapshot().audio, "available")),
              "SQ released resources invalidate output measurements");
    }

    {
        // Melodic sequence POLY (web SequencePoly.tsx) in the hosted BL-1 and
        // WT-1 editors: the strip edits the focused clip's rhythm, shares the
        // note undo history, and the session JSON carries it.
        std::printf("\n== hosted melodic POLY strip ==\n");
        SeqAudioProcessor p;
        p.prepareToPlay(48000.0, 128);
        p.applySessionJson(fable::sessionToJson(fable::factorySession()));
        auto& conductor = p.conductor();
        for (int t : { 1, 2, 3 }) if (!conductor.session().scenes[0].hasClip[(size_t)t]) conductor.createClip(0, t);
        auto findStrip = [](juce::Component& view) -> fui::SequencePolyStrip* {
            for (auto* child : view.getChildren())
                if (auto* strip = dynamic_cast<fui::SequencePolyStrip*>(child)) return strip;
            return nullptr;
        };
        const auto out = juce::File::getCurrentWorkingDirectory().getChildFile(".superpowers/sdd/port-sequencer");
        out.createDirectory();
        auto writeView = [&](juce::Component& view, const char* name) {
            const auto image = view.createComponentSnapshot(view.getLocalBounds());
            const auto file = out.getChildFile(name);
            file.deleteFile();
            if (auto stream = file.createOutputStream()) juce::PNGImageFormat().writeImageToStream(image, *stream);
        };
        {
            fui::HostedBassModel model(p);
            model.setTargetScene(0);
            fui::PitchSeqView view(model);
            view.setBounds(0, 0, 1180, 420);
            auto* strip = findStrip(view);
            check(strip && strip->isVisible() && !strip->isOpen(), "BL-1 hosted editor shows a closed POLY disclosure");
            if (strip) {
                strip->press(fui::SequencePolyStrip::disclosure);
                strip->press(fui::SequencePolyStrip::power);
                strip->press(fui::SequencePolyStrip::fit);
                for (int i = 0; i < 4; ++i) strip->press(fui::SequencePolyStrip::stepsDown);
                strip->press(fui::SequencePolyStrip::rotateDown);
                const auto& clip = conductor.session().scenes[0].clips[1];
                check(clip.hasSequenceRhythm && clip.sequenceRhythm.enabled && clip.sequenceRhythm.fit
                          && clip.sequenceRhythm.steps == 12 && clip.sequenceRhythm.rotation == 11,
                      "BL-1 strip writes the clip's POLY (ON, FIT, 12 steps, rotate wraps to 11)");
                fable::SessionData back;
                check(fable::sessionFromJson(fable::sessionToJson(conductor.session()), back)
                          && back.scenes[0].clips[1].sequenceRhythm.steps == 12,
                      "BL-1 clip POLY round-trips through the session JSON");
                view.resized();
                writeView(view, "bl1-hosted-poly-fit.png");
                view.undoEdit();
                check(conductor.session().scenes[0].clips[1].sequenceRhythm.rotation == 0,
                      "BL-1 undo steps back one POLY edit");
                for (int i = 0; i < 6; ++i) view.undoEdit();
                check(!conductor.session().scenes[0].clips[1].sequenceRhythm.enabled,
                      "BL-1 undo restores POLY OFF (clip keeps a rhythm once it had one, web parity)");
                view.redoEdit();
                check(conductor.session().scenes[0].clips[1].sequenceRhythm.enabled, "BL-1 redo re-enables POLY");
            }
        }
        {
            fui::HostedWtModel model(p, 2);
            model.setTarget(0);
            fui::NoteSeqView view(model);
            view.setBounds(0, 0, 1180, 520);
            auto* strip = findStrip(view);
            check(strip && strip->isVisible(), "WT-1 hosted editor shows the POLY strip");
            if (strip) {
                strip->press(fui::SequencePolyStrip::disclosure);
                strip->press(fui::SequencePolyStrip::power);
                for (int i = 0; i < 9; ++i) strip->press(fui::SequencePolyStrip::stepsDown);
                const auto& clip = conductor.session().scenes[0].clips[2];
                check(clip.hasSequenceRhythm && clip.sequenceRhythm.enabled && !clip.sequenceRhythm.fit
                          && clip.sequenceRhythm.steps == 7, "WT-1 strip writes a GRID 7 POLY");
                check(strip->summary() == "GRID 7", "WT-1 disclosure summary reads GRID 7");
                view.resized();
                writeView(view, "wt1-hosted-poly-grid.png");
                view.undoEdit();
                check(conductor.session().scenes[0].clips[2].sequenceRhythm.steps == 8, "WT-1 undo steps back one POLY edit");
            }
            fable::SequenceRhythm untouched;
            check(conductor.updateClipRhythm(0, 3, untouched)
                      && !conductor.session().scenes[0].clips[3].hasSequenceRhythm,
                  "a default POLY on a clip that never had one stays absent");
            check(!conductor.updateClipRhythm(0, 0, untouched), "DR-1 clips reject melodic POLY");
        }
    }

    // ---- live master audio recording (24-bit stereo WAV, lock-free) --------
    std::printf("\n== live audio recording ==\n");
    {
        auto recProc = std::make_unique<SeqAudioProcessor>();
        recProc->prepareToPlay(48000.0, 256);
        recProc->applySessionPreset(0);
        recProc->conductor().launchScene(2); // DROP A: full 4-track groove
        recProc->drainAcks();

        const auto suggested = recProc->suggestedRecordingFilename();
        check(suggested.endsWithIgnoreCase(".wav") && suggested.length() > 10,
              "suggestedRecordingFilename produces a valid .wav name");

        const auto wavFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
            .getChildFile("sq4-host-rec-test-" + juce::String(juce::Time::currentTimeMillis()) + ".wav");
        check(!recProc->isRecording(), "recorder starts idle");
        check(recProc->startRecording(wavFile), "startRecording opens a 24-bit WAV target");
        check(recProc->isRecording(), "isRecording reports true while recording");

        constexpr int totalFrames = 24000; // 0.5 s @ 48 kHz
        constexpr int blockSize = 256;
        std::vector<float> refL, refR;
        refL.reserve(totalFrames);
        refR.reserve(totalFrames);
        juce::AudioBuffer<float> buf(2, blockSize);
        juce::MidiBuffer midi;
        int done = 0;
        while (done < totalFrames) {
            const int chunk = std::min(blockSize, totalFrames - done);
            buf.setSize(2, chunk, false, false, true);
            buf.clear();
            recProc->processBlock(buf, midi);
            recProc->drainAcks();
            for (int i = 0; i < chunk; ++i) {
                refL.push_back(buf.getSample(0, i));
                refR.push_back(buf.getSample(1, i));
            }
            done += chunk;
        }
        check(recProc->recordedFrames() == (std::uint64_t)totalFrames,
              "recordedFrames tracks exact captured frames", (double)recProc->recordedFrames());
        check(std::abs(recProc->recordedSeconds() - 0.5) < 1.0e-3,
              "recordedSeconds matches captured duration", recProc->recordedSeconds());

        // Capture a visual snapshot of the SQ-4 header while actively recording.
        {
            std::unique_ptr<juce::AudioProcessorEditor> recEd(recProc->createEditor());
            recEd->setBounds(0, 0, 1290, 722);
            recEd->resized();
            auto dir = juce::File::getCurrentWorkingDirectory().getChildFile("build/fx-visuals");
            dir.createDirectory();
            if (auto out = dir.getChildFile("sq4-recording-active.png").createOutputStream()) {
                out->setPosition(0); out->truncate();
                juce::PNGImageFormat().writeImageToStream(
                    recEd->createComponentSnapshot(recEd->getLocalBounds()), *out);
            }
        }

        const auto res = recProc->stopRecording();
        check(!recProc->isRecording(), "stopRecording returns recorder to idle");
        check(res.ok && res.frames == (std::uint64_t)totalFrames && res.droppedFrames == 0
                  && std::abs(res.sampleRate - 48000.0) < 0.1,
              "stopRecording flushes all frames cleanly with zero drops", (double)res.droppedFrames);

        juce::WavAudioFormat wavFmt;
        std::unique_ptr<juce::AudioFormatReader> reader(
            wavFmt.createReaderFor(wavFile.createInputStream().release(), true));
        check(reader != nullptr, "written WAV file opens with WavAudioFormat");
        if (reader != nullptr) {
            check(reader->numChannels == 2 && reader->bitsPerSample == 24
                      && std::abs(reader->sampleRate - 48000.0) < 0.1
                      && reader->lengthInSamples == totalFrames,
                  "WAV header is 48 kHz stereo 24-bit with exact frame count",
                  (double)reader->lengthInSamples);
            juce::AudioBuffer<float> readBack(2, totalFrames);
            reader->read(&readBack, 0, totalFrames, 0, true, true);
            float peak = 0.0f, maxErr = 0.0f;
            for (int i = 0; i < totalFrames; ++i) {
                const float l = readBack.getSample(0, i), r = readBack.getSample(1, i);
                peak = std::max(peak, std::max(std::abs(l), std::abs(r)));
                maxErr = std::max(maxErr, std::max(std::abs(l - refL[(size_t)i]),
                                                   std::abs(r - refR[(size_t)i])));
            }
            check(peak > 0.05f, "recorded WAV contains audible master mix", peak);
            check(maxErr < 2.0e-5f, "recorded 24-bit WAV matches exact processBlock output", maxErr);
        }
        wavFile.deleteFile();
        recProc->releaseResources();
    }

    std::printf(failures ? "\n%d FAILURES\n" : "\nALL PASS\n", failures);
    return failures ? 1 : 0;
}
