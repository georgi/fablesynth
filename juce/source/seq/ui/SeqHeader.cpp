#include "SeqHeader.h"
#include "../../ui/Controls.h"
#include "../../ui/LookAndFeel.h"
#include "../dsp/SeqFactory.h"

#include <array>
#include <cmath>

namespace fui {

// The SQ-4 host-param resolver for fui controls (Task 9's SeqEditor.cpp
// installed this as a placeholder; SeqHeader now owns the header, so it owns
// the install too) — same pattern as bassInfoLookup/drumInfoLookup.
namespace {
const fable::ParamInfo* seqInfoLookup(const std::string& pid) {
    for (const auto& d : fable::seqParamInfo())
        if (d.pid == pid) return &d;
    return nullptr;
}
const bool g_seqResolverInstalled = [] {
    setParamInfoResolver(&seqInfoLookup);
    return true;
}();

// Minimal skin session preset select: flat near-black pill, hairline border, crisp ink.
struct SessionComboLNF : DarkLNF {
    SessionComboLNF() { setColour(juce::ComboBox::textColourId, col::text); }
    juce::Font getComboBoxFont(juce::ComboBox&) override { return monoFont(8.5f); }
    void positionComboBoxText(juce::ComboBox& box, juce::Label& label) override {
        label.setBounds(9, 0, box.getWidth() - 22, box.getHeight());
        label.setFont(monoFont(8.5f));
    }
    void drawComboBox(juce::Graphics& g, int w, int h, bool, int, int, int, int,
                      juce::ComboBox& box) override {
        auto r = juce::Rectangle<float>(0, 0, (float)w, (float)h);
        g.setColour(col::bg);
        g.fillRoundedRectangle(r, 6.0f);
        g.setColour(box.hasKeyboardFocus(false) ? juce::Colours::white.withAlpha(0.40f) : col::controlLine);
        g.drawRoundedRectangle(r.reduced(0.5f), 6.0f, 1.0f);
        juce::Path p;
        const float ax = (float)w - 15.0f, ay = (float)h * 0.5f - 1.5f;
        p.startNewSubPath(ax, ay);
        p.lineTo(ax + 3.5f, ay + 3.5f);
        p.lineTo(ax + 7.0f, ay);
        g.setColour(col::textHint);
        g.strokePath(p, juce::PathStrokeType(1.2f));
    }
};
SessionComboLNF& sessionComboLNF() { static SessionComboLNF l; return l; }
} // namespace

SeqHeader::SeqHeader(SeqAudioProcessor& p) : proc(p) {
    juce::String lastFamily;
    const auto& sessions = fable::factorySessionLibrary();
    for (int i = 0; i < proc.getNumPrograms(); ++i) {
        const juce::String family(sessions[(size_t)i].family);
        if (family != lastFamily) {
            library_.addSectionHeading(family);
            lastFamily = family;
        }
        library_.addItem(proc.getProgramName(i), i + 1);
    }
    library_.addItem("CUSTOM", proc.getNumPrograms() + 1);
    library_.setItemEnabled(proc.getNumPrograms() + 1, false);
    library_.onChange = [this] {
        const int index = library_.getSelectedId() - 1;
        if (index >= 0 && index < proc.getNumPrograms()) selectLibrarySession(index);
        shownLibrarySession_ = -2;
        refreshLibrarySelection();
    };
    library_.setLookAndFeel(&sessionComboLNF());
    addAndMakeVisible(library_);
    refreshLibrarySelection();
    startVisualTimer(*this, fui::kAnimationHz);
}

// ---- actions (also the test handles) ---------------------------------------

void SeqHeader::playClick() {
    auto& conductor = proc.conductor();
    if (conductor.playing()) conductor.stopTransport();
    else conductor.startTransport();
    repaint();
}

void SeqHeader::recordClick() {
    if (!proc.isRecording()) {
        lastRecError_ = false;
        savedBannerUntilMs_ = 0.0;
        if (!proc.startTempRecording()) {
            lastRecError_ = true;
            savedBannerUntilMs_ = juce::Time::getMillisecondCounterHiRes() + 2600.0;
        }
        repaint();
        return;
    }

    auto result = proc.stopRecording();
    repaint();
    if (!result.ok || result.frames == 0 || !result.file.existsAsFile()) {
        if (result.file.existsAsFile()) result.file.deleteFile();
        if (!result.ok) {
            lastRecError_ = true;
            savedBannerUntilMs_ = juce::Time::getMillisecondCounterHiRes() + 2600.0;
            repaint(scopeArea);
        }
        return;
    }

    const auto defaultDir = lastRecordDir_.isDirectory()
        ? lastRecordDir_
        : juce::File::getSpecialLocation(juce::File::userMusicDirectory);
    const auto initialTarget = defaultDir.getChildFile(proc.suggestedRecordingFilename());
    chooser_ = std::make_unique<juce::FileChooser>("Save audio recording", initialTarget, "*.wav");
    auto fcFlags = juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting;
    juce::Component::SafePointer<SeqHeader> safe(this);
    const juce::File tempFile = result.file;
    chooser_->launchAsync(fcFlags, [safe, tempFile](const juce::FileChooser& fc) {
        auto dest = fc.getResult();
        if (dest == juce::File{}) {
            tempFile.deleteFile();
            return;
        }
        if (!dest.hasFileExtension(".wav"))
            dest = dest.withFileExtension(".wav");
        if (dest.existsAsFile())
            dest.deleteFile();
        const bool moved = tempFile.moveFileTo(dest);
        if (safe == nullptr) return;
        auto* self = safe.getComponent();
        if (moved) {
            self->lastRecordDir_ = dest.getParentDirectory();
            self->lastRecError_ = false;
            self->savedBannerUntilMs_ = juce::Time::getMillisecondCounterHiRes() + 2800.0;
            self->repaint(self->scopeArea);
        } else {
            self->lastRecError_ = true;
            self->savedBannerUntilMs_ = juce::Time::getMillisecondCounterHiRes() + 2800.0;
            self->repaint(self->scopeArea);
            juce::AlertWindow::showMessageBoxAsync(
                juce::MessageBoxIconType::WarningIcon,
                "Could not save recording",
                "Failed to move recording to " + dest.getFullPathName()
                    + ".\nYour recording is still preserved at:\n" + tempFile.getFullPathName());
        }
    });
}

void SeqHeader::loadClick() {
    chooser_ = std::make_unique<juce::FileChooser>("Load session", juce::File{}, "*.json");
    auto fcFlags = juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles;
    // SafePointer guards against the header being torn down while the OS
    // dialog is open (same pattern as WavetableEditor::chooseFile).
    juce::Component::SafePointer<SeqHeader> safe(this);
    chooser_->launchAsync(fcFlags, [safe](const juce::FileChooser& fc) {
        if (safe == nullptr) return;
        auto* self = safe.getComponent();
        auto file = fc.getResult();
        if (file == juce::File{}) return;
        if (self->proc.applySessionJson(file.loadFileAsString())
            && self->onLibrarySessionChanged)
            self->onLibrarySessionChanged();
        self->shownLibrarySession_ = -2;
        self->refreshLibrarySelection();
        self->repaint();
    });
}

void SeqHeader::saveClick() {
    chooser_ = std::make_unique<juce::FileChooser>("Save session", juce::File{}, "*.json");
    auto fcFlags = juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting;
    juce::Component::SafePointer<SeqHeader> safe(this);
    chooser_->launchAsync(fcFlags, [safe](const juce::FileChooser& fc) {
        if (safe == nullptr) return;
        auto* self = safe.getComponent();
        auto file = fc.getResult();
        if (file == juce::File{}) return;
        file.replaceWithText(self->proc.exportSessionJson());
    });
}

void SeqHeader::selectLibrarySession(int index) {
    proc.applySessionPreset(index);
    if (onLibrarySessionChanged) onLibrarySessionChanged();
    shownLibrarySession_ = -2;
    refreshLibrarySelection();
    repaint();
}

void SeqHeader::refreshLibrarySelection() {
    const int session = proc.currentSessionPreset();
    if (shownLibrarySession_ == session) return;
    const bool changedExternally = shownLibrarySession_ != -2;
    library_.setSelectedId(session >= 0 ? session + 1 : proc.getNumPrograms() + 1,
                           juce::dontSendNotification);
    shownLibrarySession_ = session;
    // Host program changes and per-track patch steppers do not pass through
    // selectLibrarySession(). Keep any open native device bank aligned with the
    // session before its next edit can snapshot stale parameter values.
    // Ordinary clip/patch edits move a factory session to CUSTOM. They already
    // originated in the focused model, so reloading it here would overwrite
    // transient UI state (notably DR-1's selected pad patch). A non-custom
    // session appearing externally is a real recall and does need a reload.
    if (changedExternally && session >= 0 && onLibrarySessionChanged)
        onLibrarySessionChanged();
}

juce::uint32 SeqHeader::paintSignature() const {
    const auto& cond = proc.conductor();
    juce::uint32 sig = 17;
    auto mix = [&sig](int v) { sig = sig * 31u + (juce::uint32)(v + 2); };
    mix(cond.playing() ? 1 : 0);
    mix(proc.isRecording() ? 1 : 0);
    mix((int)cond.quant());
    mix((int)std::lround(swingValue() * 10000.0f));
    mix((int)std::lround(volValue() * 10000.0f));
    return sig;
}

void SeqHeader::timerCallback() {
    // Drives the library combo box, not the paint. The match serializes the
    // whole session, so keep it at ~5 Hz independently of animation cadence.
    if (++libraryPollTick_ >= kAnimationHz / 5) { libraryPollTick_ = 0; refreshLibrarySelection(); }

    // paintScope reads the newest 512 scope samples; a silent window means the
    // trace is a flat line that does not need redrawing.
    std::array<float, 512> buf;
    proc.readScope(buf.data(), (int)buf.size());
    float peak = 0.0f;
    for (float v : buf) peak = juce::jmax(peak, std::abs(v));
    const bool scopeLive = peak > 1.0e-4f;

    const auto& cond = proc.conductor();
    const auto pos = cond.songPos();
    const auto clockState = std::make_tuple(cond.playing(), pos.bar, pos.beat,
                                           (int)std::lround(cond.session().bpm));
    const bool clockChanged = clockState != lastClockState_;
    lastClockState_ = clockState;
    const bool scopeChanged = scopeLive != lastScopeLive_;
    lastScopeLive_ = scopeLive;
    const int recSec = proc.isRecording() ? (int)std::floor(proc.recordedSeconds()) : -1;
    const bool recSecChanged = recSec != lastRecSec_;
    lastRecSec_ = recSec;
    const bool savedBanner = !proc.isRecording()
        && juce::Time::getMillisecondCounterHiRes() < savedBannerUntilMs_;
    const bool bannerChanged = savedBanner != lastSavedBanner_;
    lastSavedBanner_ = savedBanner;
    const juce::uint32 sig = paintSignature();
    juce::Rectangle<int> clockDirty;
    if (clockChanged) {
        const auto nextDamage = clockDamage();
        clockDirty = nextDamage.getUnion(lastClockDamage_);
        lastClockDamage_ = nextDamage;
    }
    if (sig != lastSig_) { lastSig_ = sig; repaint(); return; }
    if (clockChanged) repaint(clockDirty);
    if (scopeLive || scopeChanged || recSecChanged || bannerChanged) repaint(scopeArea);
}

juce::Rectangle<int> SeqHeader::clockDamage() const {
    // Include the dot glow and the actual text width (large bar/BPM values
    // can extend beyond the nominal clock slot). This also erases old text.
    const auto text = "BAR " + juce::String(proc.conductor().songPos().bar).paddedLeft('0', 2)
        + juce::String::fromUTF8(" \xc2\xb7 ")
        + juce::String((int)std::lround(proc.conductor().session().bpm)) + " BPM";
    const int width = juce::jmax(clockLineArea.getWidth(),
        (int)std::ceil(juce::GlyphArrangement::getStringWidth(monoFont(9.0f), text)) + 2);
    return beatsArea.expanded(2).getUnion(clockLineArea.withWidth(width));
}

void SeqHeader::quantStep(int d) {
    proc.conductor().cycleQuant(d);
    // Mirror the new value into the "quant" APVTS param so hosts can see it.
    // v1 stays one-directional (header -> conductor -> APVTS): host-driven
    // quant automation is not wired back into the conductor (Task 10 brief).
    if (auto* param = proc.apvts.getParameter("quant")) {
        const int idx = (int)proc.conductor().quant();
        param->setValueNotifyingHost(param->convertTo0to1((float)idx));
    }
    repaint();
}

// ---- value sources -----------------------------------------------------------

float SeqHeader::swingValue() const { return (float)proc.conductor().swing(); }

juce::RangedAudioParameter* SeqHeader::volParam() const {
    return dynamic_cast<juce::RangedAudioParameter*>(proc.apvts.getParameter("master"));
}
float SeqHeader::volValue() const {
    auto* p = volParam();
    return p ? p->getValue() : 0.75f;
}

// ---- mouse -------------------------------------------------------------------

void SeqHeader::mouseDown(const juce::MouseEvent& e) {
    const auto pos = e.getPosition();
    if (playBtn.contains(pos))            playClick();
    else if (recBtn.contains(pos))        recordClick();
    else if (quantPrevBtn.contains(pos))  quantStep(-1);
    else if (quantNextBtn.contains(pos))  quantStep(+1);
    else if (loadBtn.contains(pos))       loadClick();
    else if (saveBtn.contains(pos))       saveClick();
    else if (masterFxBtn.contains(pos))   { if (onMasterFxToggle) onMasterFxToggle(); }
    else if (swingKnob.contains(pos))     { dragging_ = Drag::Swing; lastY_ = e.position.y; }
    else if (volKnob.contains(pos)) {
        dragging_ = Drag::Vol;
        lastY_ = e.position.y;
        if (auto* p = volParam()) p->beginChangeGesture();
    }
}

void SeqHeader::mouseDrag(const juce::MouseEvent& e) {
    if (dragging_ == Drag::None) return;
    const float dy = lastY_ - e.position.y;
    lastY_ = e.position.y;
    const float delta = dy * (e.mods.isShiftDown() ? 0.0008f : 0.005f);
    if (dragging_ == Drag::Swing) {
        proc.conductor().setSwing(juce::jlimit(0.0f, 1.0f, swingValue() + delta));
    } else if (dragging_ == Drag::Vol) {
        if (auto* p = volParam())
            p->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, p->getValue() + delta));
    }
    repaint();
}

void SeqHeader::mouseMove(const juce::MouseEvent& e) {
    const auto pos = e.getPosition();
    const bool clickable = playBtn.contains(pos) || recBtn.contains(pos)
        || quantPrevBtn.contains(pos) || quantNextBtn.contains(pos)
        || loadBtn.contains(pos) || saveBtn.contains(pos) || masterFxBtn.contains(pos);
    setMouseCursor(clickable ? juce::MouseCursor::PointingHandCursor
                             : juce::MouseCursor::NormalCursor);
}

void SeqHeader::mouseUp(const juce::MouseEvent&) {
    if (dragging_ == Drag::Vol) { if (auto* p = volParam()) p->endChangeGesture(); }
    dragging_ = Drag::None;
}

void SeqHeader::mouseDoubleClick(const juce::MouseEvent& e) {
    const auto pos = e.getPosition();
    if (swingKnob.contains(pos)) {
        proc.conductor().setSwing(0.0);
    } else if (volKnob.contains(pos)) {
        if (auto* p = volParam()) {
            // JUCE delivers a double-click as mouseDown/mouseUp/mouseDown/
            // mouseDoubleClick/mouseUp: the second mouseDown already opened a
            // change gesture (dragging_ == Drag::Vol) that the trailing
            // mouseUp will close, so don't nest a second begin/end pair here
            // -- just set the value. Only wrap our own pair if a gesture
            // somehow isn't already open (e.g. this fired without the usual
            // mouseDown, in a test).
            const bool gestureOpen = dragging_ == Drag::Vol;
            if (!gestureOpen) p->beginChangeGesture();
            p->setValueNotifyingHost(p->getDefaultValue());
            if (!gestureOpen) p->endChangeGesture();
        }
    }
    repaint();
}

// ---- layout --------------------------------------------------------------

// Header internals, absolute-positioned to the calibration table
// (.superpowers/sdd/typography-calibration.md, "Header internals"), converted
// to header-local coordinates (web absolute minus the header's own rack
// origin (18,14)). Flow order left-to-right: logo, play, library/session
// select, quant, clock, [gap], scope, LOAD/SAVE (JUCE-only, parked in the
// web's narrow help-icon slot), master knobs.
// Re-pitched for the VST's half-height 44px header (2026-07-18, matching the
// web's bb7f768 pass): every group is a compact version of its old self,
// re-centered on the header's y=22 midline. x positions are unchanged from
// the web-derived table (only y/height move, and the knob circles/logo
// shrink to match the web's smaller right-side controls).
void SeqHeader::resized() {
    headerLayer_ = {};
    headerForegroundLayer_ = {};
    clockLayer_ = {};
    composedHeaderLayer_ = {};
    scopeLabelLayer_ = {};
    logoArea = { 17, 12, 175, 20 };

    playBtn = { 206, 9, 34, 26 };
    recBtn  = { 246, 9, 34, 26 };

    // Web .sq-session-preset: a stacked micro-label over a 20px select pill.
    libraryLabelArea = { 292, 5, 150, 8 };
    library_.setBounds(292, 15, 190, 20);

    auto quantGroup = juce::Rectangle<int>(496, 11, 139, 21);
    quantTagArea = quantGroup.removeFromLeft(40).withSizeKeepingCentre(40, 16);
    quantGroup.removeFromLeft(4);
    quantPrevBtn = quantGroup.removeFromLeft(15).withSizeKeepingCentre(15, 15);
    quantGroup.removeFromLeft(5);
    quantValArea = quantGroup.removeFromLeft(56).withSizeKeepingCentre(56, 20);
    quantGroup.removeFromLeft(5);
    quantNextBtn = quantGroup.removeFromLeft(15).withSizeKeepingCentre(15, 15);

    auto clockArea = juce::Rectangle<int>(649, 10, 112, 23);
    beatsArea = clockArea.removeFromTop(8); // beat-dot row
    clockLineArea = clockArea;

    scopeArea = { 903, 9, 190, 26 };
    masterFxBtn = { 765, 11, 126, 21 };

    // LOAD/SAVE (JUCE-only surface, no web equivalent): a compact stacked
    // pair -- side-by-side doesn't leave enough width per button to read
    // "LOAD"/"SAVE" at this font, so this stays a tight 2x15 stack,
    // re-centered for the 44px header.
    auto helpSlot = juce::Rectangle<int>(1096, 5, 48, 34);
    loadBtn = helpSlot.removeFromTop(15);
    helpSlot.removeFromTop(4);
    saveBtn = helpSlot;

    // Master knobs: 24px circles (paintKnob) + a tiny label, centered in 44.
    auto knobsArea = juce::Rectangle<int>(1147, 5, 90, 34);
    swingKnob = knobsArea.removeFromLeft(45).withSizeKeepingCentre(44, 34);
    volKnob = knobsArea.withSizeKeepingCentre(44, 34);
}

// ---- paint -----------------------------------------------------------------

void SeqHeader::paint(juce::Graphics& g) {
    const float scale = juce::jmax(0.01f, g.getInternalContext().getPhysicalPixelScaleFactor());
    const int w = juce::roundToInt(getWidth() * scale), h = juce::roundToInt(getHeight() * scale);
    if (w <= 0 || h <= 0) return;
    const auto& cond = proc.conductor();
    const auto state = std::make_tuple(cond.playing(), proc.isRecording(), (int)cond.quant(), swingValue(), volValue());
    const bool headerChanged = headerLayer_.getWidth() != w || headerLayer_.getHeight() != h
        || headerScale_ != scale || cachedState_ != state || headerAccent_ != accentA();
    if (headerChanged) {
        ++cacheBuildCount_;
        cachedState_ = state;
        headerAccent_ = accentA();
        headerScale_ = scale;
        headerLayer_ = juce::Image(juce::Image::ARGB, w, h, true);
        juce::Graphics hg(headerLayer_);
        hg.addTransform(juce::AffineTransform::scale(scale));
        paintHeader(hg);
        headerForegroundLayer_ = juce::Image(juce::Image::ARGB, w, h, true);
        juce::Graphics fg(headerForegroundLayer_);
        fg.addTransform(juce::AffineTransform::scale(scale));
        paintHeaderForeground(fg);
    }
    const auto pos = cond.songPos();
    const auto clockState = std::make_tuple(cond.playing(), pos.bar, pos.beat,
                                           (int)std::lround(cond.session().bpm));
    const auto oldClockPixelBounds = clockPixelBounds_;
    const bool clockChanged = !clockLayer_.isValid() || clockScale_ != scale || cachedClockState_ != clockState;
    if (clockChanged) {
        ++clockBuildCount_;
        cachedClockState_ = clockState;
        clockScale_ = scale;
        // Crop on physical pixel boundaries, not logical ones: at fractional
        // scale the clock keeps exactly the same raster phase as the panel.
        const auto bounds = clockDamage().getIntersection(getLocalBounds());
        const int left = (int)std::floor(bounds.getX() * scale);
        const int top = (int)std::floor(bounds.getY() * scale);
        const int right = (int)std::ceil(bounds.getRight() * scale);
        const int bottom = (int)std::ceil(bounds.getBottom() * scale);
        clockPixelBounds_ = { left, top, right - left, bottom - top };
        clockLayer_ = juce::Image(juce::Image::ARGB, juce::jmax(1, right - left),
                                  juce::jmax(1, bottom - top), true);
        juce::Graphics cg(clockLayer_);
        cg.addTransform(juce::AffineTransform::scale(scale).translated((float)-left, (float)-top));
        cg.reduceClipRegion(getLocalBounds());
        paintClock(cg);
    }
    if (headerChanged || clockChanged || !composedHeaderLayer_.isValid()) {
        const bool rebuild = headerChanged || composedHeaderLayer_.getWidth() != w
            || composedHeaderLayer_.getHeight() != h;
        if (rebuild) composedHeaderLayer_ = juce::Image(juce::Image::ARGB, w, h, true);
        const auto damage = oldClockPixelBounds.getUnion(clockPixelBounds_);
        if (!rebuild) composedHeaderLayer_.clear(damage, juce::Colours::transparentBlack);
        juce::Graphics composed(composedHeaderLayer_);
        if (!rebuild) composed.reduceClipRegion(damage);
        composed.setImageResamplingQuality(juce::Graphics::lowResamplingQuality);
        composed.setColour(juce::Colours::white);
        // Replace clock damage with its stationary background, then restore
        // the original clock-before-session/knobs order. All coordinates here
        // are physical pixels, so no extra resampling changes the raster.
        composed.drawImageAt(headerLayer_, 0, 0);
        composed.drawImageAt(clockLayer_, clockPixelBounds_.getX(), clockPixelBounds_.getY());
        composed.drawImageAt(headerForegroundLayer_, 0, 0);
    }
    {
        juce::Graphics::ScopedSaveState save(g);
        g.setImageResamplingQuality(juce::Graphics::lowResamplingQuality);
        g.setColour(juce::Colours::white);
        g.drawImageTransformed(composedHeaderLayer_, juce::AffineTransform::scale(1.0f / scale));
    }
    paintScope(g);
    if (scopeLabelLayer_.getWidth() != w || scopeLabelLayer_.getHeight() != h
        || scopeLabelScale_ != scale) {
        ++scopeLabelBuildCount_;
        scopeLabelScale_ = scale;
        scopeLabelLayer_ = juce::Image(juce::Image::ARGB, w, h, true);
        juce::Graphics lg(scopeLabelLayer_);
        lg.addTransform(juce::AffineTransform::scale(scale));
        paintScopeLabel(lg);
    }
    {
        juce::Graphics::ScopedSaveState save(g);
        g.setImageResamplingQuality(juce::Graphics::lowResamplingQuality);
        g.setColour(juce::Colours::white);
        g.drawImageTransformed(scopeLabelLayer_, juce::AffineTransform::scale(1.0f / scale));
    }
}

void SeqHeader::paintHeader(juce::Graphics& g) {
    drawPanel(g, getLocalBounds().toFloat(), 10.0f);

    // Minimal wordmark: thin wide-tracked FABLESEQ in primary ink + dim SQ—4.
    auto lb = logoArea;
    const auto logoFont = dispFont(14.5f);
    g.setFont(logoFont);
    auto spacedWidth = [&](const juce::String& s, float tracking) {
        float total = 0;
        for (int i = 0; i < s.length(); ++i)
            total += juce::GlyphArrangement::getStringWidth(logoFont, s.substring(i, i + 1)) + tracking;
        return total - tracking;
    };
    const int titleW = (int)std::ceil(spacedWidth("FABLESEQ", 3.4f)) + 2;
    g.setColour(col::text);
    drawSpaced(g, "FABLESEQ", lb.removeFromLeft(titleW), 3.4f);
    lb.removeFromLeft(8);
    g.setColour(col::textDim);
    g.setFont(monoFont(8.5f));
    drawSpaced(g, juce::String::fromUTF8("SQ\xe2\x80\x94" "4"), lb, 2.2f);

    paintButtons(g);
    paintQuant(g);
}

void SeqHeader::paintHeaderForeground(juce::Graphics& g) {
    g.setColour(col::textDim);
    g.setFont(monoFont(7.0f));
    drawSpaced(g, "SESSION", libraryLabelArea, 1.4f);

    paintKnob(g, swingKnob, "SWING", swingValue());
    paintKnob(g, volKnob, "VOL", volValue());
}

void SeqHeader::paintButtons(juce::Graphics& g) {
    const bool playing = proc.conductor().playing();
    auto drawBtn = [&](juce::Rectangle<int> r, const juce::String& txt, bool on) {
        auto rf = r.toFloat();
        g.setColour(on ? col::text : col::bg);
        g.fillRoundedRectangle(rf, 6.0f);
        g.setColour(on ? col::text : col::controlLine);
        g.drawRoundedRectangle(rf.reduced(0.5f), 6.0f, 1.0f);
        g.setColour(on ? col::bg : col::textHint);
        g.setFont(monoFont(9.5f));
        g.drawText(txt, r, juce::Justification::centred);
    };
    // Transport Play/Stop: inverted ink when playing, hairline outline when stopped.
    drawBtn(playBtn, "", playing);
    {
        auto ir = playBtn.toFloat().withSizeKeepingCentre(10.0f, 10.0f);
        g.setColour(playing ? col::bg : col::text);
        g.fillPath(playing ? iconStop(ir) : iconPlay(ir.reduced(1.0f, 0.0f)));
    }
    {
        const bool recording = proc.isRecording();
        const juce::Colour recRed { 0xffe85d6b };
        const juce::Colour recIdle { 0xffb84c57 };
        auto rf = recBtn.toFloat();
        g.setColour(recording ? juce::Colour(0xff231013) : col::bg);
        g.fillRoundedRectangle(rf, 6.0f);
        g.setColour(recording ? recRed : col::controlLine);
        g.drawRoundedRectangle(rf.reduced(0.5f), 6.0f, 1.0f);
        auto dot = rf.withSizeKeepingCentre(8.0f, 8.0f);
        g.setColour(recording ? recRed : recIdle);
        g.fillEllipse(dot);
    }
    drawBtn(loadBtn, "LOAD", false);
    drawBtn(saveBtn, "SAVE", false);
    {   // MASTER FX: Minimal monochrome toggle (inverted ink when open).
        const bool masterFxOpen = isMasterFxOpen && isMasterFxOpen();
        drawBtn(masterFxBtn, "MASTER FX", masterFxOpen);
    }
}

void SeqHeader::paintQuant(juce::Graphics& g) {
    g.setColour(col::textDim);
    g.setFont(monoFont(8.0f));
    drawSpaced(g, "QUANT", quantTagArea, 1.6f);

    auto drawStep = [&](juce::Rectangle<int> r, bool pointsRight) {
        auto tr = r.toFloat().withSizeKeepingCentre(4.0f, 7.0f);
        juce::Path p;
        if (pointsRight) p.addTriangle(tr.getX(), tr.getY(), tr.getX(), tr.getBottom(), tr.getRight(), tr.getCentreY());
        else             p.addTriangle(tr.getRight(), tr.getY(), tr.getRight(), tr.getBottom(), tr.getX(), tr.getCentreY());
        g.setColour(col::textDim);
        g.fillPath(p);
    };
    drawStep(quantPrevBtn, false);
    drawStep(quantNextBtn, true);

    const auto label = quantLabel();
    g.setColour(col::bg);
    g.fillRoundedRectangle(quantValArea.toFloat(), 5.0f);
    g.setColour(col::controlLine);
    g.drawRoundedRectangle(quantValArea.toFloat().reduced(0.5f), 5.0f, 1.0f);
    g.setColour(col::text);
    g.setFont(monoFont(9.5f));
    g.drawText(label, quantValArea, juce::Justification::centred);
}

juce::String SeqHeader::quantLabel() const {
    const auto q = proc.conductor().quant();
    return q == fable::Quant::Bar ? "1 BAR" : q == fable::Quant::Quarter ? "1/4" : "OFF";
}

void SeqHeader::paintClock(juce::Graphics& g) {
    const bool playing = proc.conductor().playing();
    const auto pos = proc.conductor().songPos();

    auto r = beatsArea;
    const int tickW = 12, tickH = 2, gap = 4;
    for (int i = 0; i < 4; ++i) {
        auto d = r.removeFromLeft(tickW).withSizeKeepingCentre(tickW, tickH);
        r.removeFromLeft(gap);
        const bool on = playing && pos.beat == i;
        g.setColour(on ? col::text : juce::Colours::white.withAlpha(0.14f));
        g.fillRect(d.toFloat());
    }

    // Minimal clock line: crisp primary ink values, low-ink labels.
    g.setFont(monoFont(9.0f));
    float x = (float)clockLineArea.getX();
    auto seg = [&](const juce::String& txt, juce::Colour c) {
        g.setColour(c);
        auto r2 = juce::Rectangle<float>(x, (float)clockLineArea.getY(), 200.0f,
                                         (float)clockLineArea.getHeight());
        g.drawText(txt, r2.toNearestInt(), juce::Justification::centredLeft, false);
        x += juce::GlyphArrangement::getStringWidth(g.getCurrentFont(), txt);
    };
    seg("BAR ", col::textDim);
    seg(juce::String(pos.bar).paddedLeft('0', 2), col::text);
    seg(juce::String::fromUTF8(" \xc2\xb7 "), col::textDim);
    seg(juce::String((int)std::lround(proc.conductor().session().bpm)), col::text);
    seg(" BPM", col::textDim);
}

void SeqHeader::paintScope(juce::Graphics& g) {
    drawDisplayBox(g, scopeArea.toFloat(), 6.0f);

    constexpr int N = 512;
    std::array<float, N> buf;
    proc.readScope(buf.data(), N);

    const float w = (float)scopeArea.getWidth(), h = (float)scopeArea.getHeight();
    const float x0 = (float)scopeArea.getX(), y0 = (float)scopeArea.getY();
    juce::Path path;
    for (int i = 0; i < N; ++i) {
        const float x = x0 + (static_cast<float>(i) / static_cast<float>(N - 1)) * w;
        const float y = y0 + h * 0.5f - buf[(size_t)i] * h * 0.46f;
        if (i == 0) path.startNewSubPath(x, y); else path.lineTo(x, y);
    }
    g.setColour(col::text.withAlpha(0.80f));
    g.strokePath(path, juce::PathStrokeType(1.0f));

    auto statusArea = scopeArea.reduced(6, 3).removeFromTop(10);
    if (proc.isRecording()) {
        const int totalSec = juce::jmax(0, (int)std::floor(proc.recordedSeconds()));
        const juce::String clock = juce::String(totalSec / 60).paddedLeft('0', 2)
            + ":" + juce::String(totalSec % 60).paddedLeft('0', 2);
        const juce::Colour recRed { 0xffff5a67 };
        auto dot = juce::Rectangle<float>((float)statusArea.getX(),
                                          statusArea.toFloat().getCentreY() - 2.5f, 5.0f, 5.0f);
        g.setColour(recRed);
        g.fillEllipse(dot);
        g.setFont(monoFont(7.0f));
        g.drawText("REC " + clock, statusArea.withTrimmedLeft(8), juce::Justification::centredLeft, false);
    } else if (juce::Time::getMillisecondCounterHiRes() < savedBannerUntilMs_) {
        g.setColour(lastRecError_ ? juce::Colour(0xffff5a67) : accentA());
        g.setFont(monoFont(7.0f));
        g.drawText(lastRecError_ ? "REC ERR" : "SAVED WAV", statusArea, juce::Justification::centredLeft, false);
    }
}

void SeqHeader::paintScopeLabel(juce::Graphics& g) {
    g.setColour(col::textDim);
    g.setFont(monoFont(7.0f));
    drawSpaced(g, "SUM", scopeArea.reduced(6, 3).removeFromTop(10), 2.0f,
               juce::Justification::right);
}

void SeqHeader::paintKnob(juce::Graphics& g, juce::Rectangle<int> r, const juce::String& label, float v) {
    const float d = 24.0f;
    auto circle = juce::Rectangle<float>(0, 0, d, d).withCentre(
        juce::Point<float>((float)r.getCentreX(), (float)r.getY() + d * 0.5f));

    const float a0 = -135.0f, a1 = 135.0f;
    const float deg = a0 + (a1 - a0) * juce::jlimit(0.0f, 1.0f, v);
    // JUCE angles are clockwise from 12 o'clock, which already puts -135/+135
    // at the lower-left/lower-right "knob rest" positions -- no extra offset.
    auto toRad = [](float degv) { return juce::degreesToRadians(degv); };

    g.setColour(col::knobBody);
    g.fillEllipse(circle);
    g.setColour(col::controlLine);
    g.drawEllipse(circle, 1.0f);

    const float rr = d * 0.5f - 2.0f;
    const juce::Point<float> c = circle.getCentre();
    juce::Path track, arc;
    track.addCentredArc(c.x, c.y, rr, rr, 0.0f, toRad(a0), toRad(a1), true);
    arc.addCentredArc(c.x, c.y, rr, rr, 0.0f, toRad(a0), toRad(deg), true);
    g.setColour(juce::Colours::white.withAlpha(0.10f));
    g.strokePath(track, juce::PathStrokeType(1.3f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    g.setColour(col::text);
    g.strokePath(arc, juce::PathStrokeType(1.3f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

    juce::Point<float> tip = c.getPointOnCircumference(rr, toRad(deg));
    g.setColour(col::ptr);
    g.drawLine({ c, tip }, 1.2f);

    auto labelArea = r.withY(r.getY() + (int)d + 2).withHeight(8);
    g.setColour(col::textDim);
    g.setFont(monoFont(6.0f));
    g.drawText(label, labelArea, juce::Justification::centred);
}

} // namespace fui
