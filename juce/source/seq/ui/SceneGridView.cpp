#include "SceneGridView.h"
#include "../../ui/Controls.h"
#include "../dsp/SeqModel.h"
#include "../../ui/ProgressionBrowserView.h"

#include <cmath>

namespace fui {

namespace {
// 0.8s pulse, matches the web's sq-qpulse keyframe (opacity 0.2..1).
float qpulse() {
    const double t = juce::Time::getMillisecondCounterHiRes() / 1000.0;
    return static_cast<float>(0.2 + 0.8 * (0.5 - 0.5 * std::cos(2.0 * juce::MathConstants<double>::pi * t / 0.8)));
}

// A slower triangular fade than the launch pulse. It is deliberately amber
// and contracts inward below, so a queued stop cannot be mistaken for a clip
// waiting to launch.
float stopPulse() {
    const double t = std::fmod(juce::Time::getMillisecondCounterHiRes() / 1000.0, 1.1) / 1.1;
    return static_cast<float>(t < 0.5 ? t * 2.0 : (1.0 - t) * 2.0);
}
} // namespace

SceneGridView::SceneGridView(SeqAudioProcessor& p) : proc(p) { startVisualTimer(*this, fui::kAnimationHz); }

// ---- actions (also the test handles) ---------------------------------------

bool SceneGridView::isPassThrough(int s, int t) const {
    const auto& scenes = proc.conductor().session().scenes;
    if (s < 0 || s >= (int)scenes.size()) return false;
    for (int x : scenes[(size_t)s].pass) if (x == t) return true;
    return false;
}

void SceneGridView::cellClick(int s, int t) {
    auto& cond = proc.conductor();
    const auto& scenes = cond.session().scenes;
    if (s < 0 || s >= (int)scenes.size() || t < 0 || t >= kTracks) return;

    if (!scenes[(size_t)s].hasClip[(size_t)t]) {
        if (!isPassThrough(s, t)) cond.stopTrack(t);
        return;
    }
    if (cond.ownerOf(t) == s) {
        if (cond.queueOf(t) != fable::SQ_STOP) cond.stopTrack(t);
    }
    else cond.launch(t, s);
}

void SceneGridView::cellRightClick(int s, int t) {
    const auto& scenes = proc.conductor().session().scenes;
    if (s < 0 || s >= (int)scenes.size() || t < 0 || t >= kTracks) return;
    if (scenes[(size_t)s].hasClip[(size_t)t]) return; // only empty cells toggle pass-through
    proc.conductor().togglePassThrough(s, t);
}

void SceneGridView::cellEditClick(int s, int t) { if (onEditClip) onEditClip(s, t); }

bool SceneGridView::cellAudible(int s, int t) const {
    const auto& cond = proc.conductor();
    return cond.ownerOf(t) == s && cond.trackAudible(t);
}

bool SceneGridView::cellStopping(int s, int t) const {
    const auto& cond = proc.conductor();
    return cond.ownerOf(t) == s && cond.queueOf(t) == fable::SQ_STOP;
}

void SceneGridView::sceneLaunch(int s) { proc.conductor().launchScene(s); }
void SceneGridView::sceneMute(int s)   { proc.conductor().toggleSceneMute(s); }
void SceneGridView::sceneStop(int s)   { proc.conductor().stopScene(s); }

// ---- selection --------------------------------------------------------------

void SceneGridView::selectCell(int s, int t) {
    const int scenes = (int)proc.conductor().session().scenes.size();
    if (s < 0 || s >= scenes || t < 0 || t >= kTracks) return;
    selAnchorS_ = selHeadS_ = s;
    selAnchorT_ = selHeadT_ = t;
    repaint();
}

void SceneGridView::extendSelection(int s, int t) {
    if (!hasSelection()) { selectCell(s, t); return; }
    const int scenes = (int)proc.conductor().session().scenes.size();
    if (s < 0 || s >= scenes || t < 0 || t >= kTracks) return;
    selHeadS_ = s;
    selHeadT_ = t;
    repaint();
}

void SceneGridView::clearSelection() {
    selAnchorS_ = selAnchorT_ = selHeadS_ = selHeadT_ = -1;
    repaint();
}

bool SceneGridView::cellSelected(int s, int t) const {
    if (!hasSelection()) return false;
    return s >= juce::jmin(selAnchorS_, selHeadS_) && s <= juce::jmax(selAnchorS_, selHeadS_)
        && t >= juce::jmin(selAnchorT_, selHeadT_) && t <= juce::jmax(selAnchorT_, selHeadT_);
}

void SceneGridView::selectAll() {
    const int scenes = (int)proc.conductor().session().scenes.size();
    if (scenes == 0) return;
    selAnchorS_ = 0; selAnchorT_ = 0;
    selHeadS_ = scenes - 1; selHeadT_ = kTracks - 1;
    repaint();
}

void SceneGridView::moveSelection(int ds, int dt, bool extend) {
    const int scenes = (int)proc.conductor().session().scenes.size();
    if (scenes == 0) return;
    if (!hasSelection()) { selectCell(0, 0); return; }
    const int s = juce::jlimit(0, scenes - 1, selHeadS_ + ds);
    const int t = juce::jlimit(0, kTracks - 1, selHeadT_ + dt);
    if (extend) extendSelection(s, t);
    else selectCell(s, t);
}

// ---- editing verbs -----------------------------------------------------------

fable::ClipClipboardData SceneGridView::captureSelection() const {
    fable::ClipClipboardData data;
    if (!hasSelection()) return data;
    const auto& sess = proc.conductor().session();
    const int s0 = juce::jmin(selAnchorS_, selHeadS_);
    const int s1 = juce::jmin((int)sess.scenes.size() - 1, juce::jmax(selAnchorS_, selHeadS_));
    const int t0 = juce::jmin(selAnchorT_, selHeadT_), t1 = juce::jmax(selAnchorT_, selHeadT_);
    if (s0 > s1) return data;
    for (int t = t0; t <= t1; ++t)
        data.machines.push_back(sess.tracks[(size_t)t].machine);
    for (int s = s0; s <= s1; ++s) {
        std::vector<fable::ClipData> row;
        std::vector<bool> has;
        for (int t = t0; t <= t1; ++t) {
            const bool h = sess.scenes[(size_t)s].hasClip[(size_t)t];
            has.push_back(h);
            row.push_back(h ? sess.scenes[(size_t)s].clips[(size_t)t] : fable::ClipData {});
        }
        data.cells.push_back(std::move(row));
        data.hasCell.push_back(std::move(has));
    }
    return data;
}

bool SceneGridView::selCopy() {
    if (!hasSelection()) return false;
    const juce::String json = fable::clipClipboardToJson(captureSelection());
    juce::SystemClipboard::copyTextToClipboard(json);
    localClipboard_ = json;
    return true;
}

bool SceneGridView::selDelete() {
    if (!hasSelection()) return false;
    auto& cond = proc.conductor();
    const auto& sess = cond.session();
    const int s0 = juce::jmin(selAnchorS_, selHeadS_);
    const int s1 = juce::jmin((int)sess.scenes.size() - 1, juce::jmax(selAnchorS_, selHeadS_));
    const int t0 = juce::jmin(selAnchorT_, selHeadT_), t1 = juce::jmax(selAnchorT_, selHeadT_);
    bool any = false;
    for (int s = s0; s <= s1; ++s)
        for (int t = t0; t <= t1; ++t)
            if (sess.scenes[(size_t)s].hasClip[(size_t)t]) any = true;
    if (!any) return false;
    proc.pushUndoSnapshot();
    for (int s = s0; s <= s1; ++s)
        for (int t = t0; t <= t1; ++t)
            if (cond.session().scenes[(size_t)s].hasClip[(size_t)t]) cond.deleteClip(s, t);
    repaint();
    return true;
}

bool SceneGridView::selCut() {
    if (!selCopy()) return false;
    selDelete(); // cut of an all-empty rectangle copies nulls, deletes nothing
    return true;
}

bool SceneGridView::pasteData(const fable::ClipClipboardData& data, int atS, int atT) {
    auto& cond = proc.conductor();
    const auto& sess = cond.session();
    const int scenes = (int)sess.scenes.size();
    struct Op { int s, t; const fable::ClipData* clip; };
    std::vector<Op> ops;
    for (int r = 0; r < (int)data.cells.size(); ++r) {
        for (int c = 0; c < (int)data.machines.size(); ++c) {
            if (!data.hasCell[(size_t)r][(size_t)c]) continue;    // null slot: paste nothing
            const int s = atS + r, t = atT + c;
            if (s < 0 || s >= scenes || t < 0 || t >= kTracks) continue; // clamp at edges
            if (sess.tracks[(size_t)t].machine != data.machines[(size_t)c]) continue; // skip column
            ops.push_back({ s, t, &data.cells[(size_t)r][(size_t)c] });
        }
    }
    if (ops.empty()) return false;
    proc.pushUndoSnapshot();
    for (const auto& op : ops) cond.pasteClip(op.s, op.t, *op.clip);
    repaint();
    return true;
}

bool SceneGridView::selPaste() {
    if (!hasSelection()) return false;
    fable::ClipClipboardData data;
    if (!fable::clipClipboardFromJson(juce::SystemClipboard::getTextFromClipboard(), data)
        && !fable::clipClipboardFromJson(localClipboard_, data))
        return false;
    return pasteData(data, juce::jmin(selAnchorS_, selHeadS_), juce::jmin(selAnchorT_, selHeadT_));
}

bool SceneGridView::selDuplicate() {
    if (!hasSelection()) return false;
    const auto data = captureSelection();
    const int s1 = juce::jmax(selAnchorS_, selHeadS_);
    const int t0 = juce::jmin(selAnchorT_, selHeadT_);
    return pasteData(data, s1 + 1, t0); // one scene below the bottom edge
}

// ---- drag-and-drop -----------------------------------------------------------

void SceneGridView::dragBlock(int fromS, int fromT, int& s0, int& t0, int& s1, int& t1) const {
    if (hasSelection() && cellSelected(fromS, fromT)) {
        s0 = juce::jmin(selAnchorS_, selHeadS_); s1 = juce::jmax(selAnchorS_, selHeadS_);
        t0 = juce::jmin(selAnchorT_, selHeadT_); t1 = juce::jmax(selAnchorT_, selHeadT_);
    } else {
        s0 = s1 = fromS;
        t0 = t1 = fromT;
    }
}

bool SceneGridView::dropCells(int fromS, int fromT, int toS, int toT, bool copy) {
    auto& cond = proc.conductor();
    const auto& sess = cond.session();
    const int scenes = (int)sess.scenes.size();
    if (fromS < 0 || fromS >= scenes || fromT < 0 || fromT >= kTracks) return false;
    if (toS < 0 || toS >= scenes || toT < 0 || toT >= kTracks) return false;
    if (!sess.scenes[(size_t)fromS].hasClip[(size_t)fromT]) return false;
    if (fromS == toS && fromT == toT) return false;

    int s0, t0, s1, t1;
    dragBlock(fromS, fromT, s0, t0, s1, t1);
    const int ds = toS - fromS, dt = toT - fromT;

    // capture sources first so overlapping move targets read pre-move bytes.
    // Only cells whose destination is in-grid and machine-compatible become
    // sources: skipped cells stay put (web gridEdit.ts moveWrites parity) —
    // they must never be deleted by the move branch below.
    struct Src { int s, t; fable::ClipData clip; };
    std::vector<Src> srcs;
    struct Op { int s, t; size_t src; };
    std::vector<Op> ops;
    for (int s = s0; s <= s1 && s < scenes; ++s) {
        for (int t = t0; t <= t1; ++t) {
            if (!sess.scenes[(size_t)s].hasClip[(size_t)t]) continue;
            const int ns = s + ds, nt = t + dt;
            if (ns < 0 || ns >= scenes || nt < 0 || nt >= kTracks) continue;
            if (sess.tracks[(size_t)nt].machine != sess.tracks[(size_t)t].machine) continue;
            srcs.push_back({ s, t, sess.scenes[(size_t)s].clips[(size_t)t] });
            ops.push_back({ ns, nt, srcs.size() - 1 });
        }
    }
    if (ops.empty()) return false;

    proc.pushUndoSnapshot();
    if (!copy)
        for (const auto& src : srcs)
            cond.deleteClip(src.s, src.t);
    for (const auto& op : ops) cond.pasteClip(op.s, op.t, srcs[op.src].clip);

    // selection follows the block, clamped into the grid
    selAnchorS_ = juce::jlimit(0, scenes - 1, s0 + ds);
    selAnchorT_ = juce::jlimit(0, kTracks - 1, t0 + dt);
    selHeadS_ = juce::jlimit(0, scenes - 1, s1 + ds);
    selHeadT_ = juce::jlimit(0, kTracks - 1, t1 + dt);
    repaint();
    return true;
}

bool SceneGridView::dropHighlight(int s, int t) const {
    if (!dragActive_ || dragCancelled_ || hoverS_ < 0 || dragFromS_ < 0) return false;
    const auto& sess = proc.conductor().session();
    int s0, t0, s1, t1;
    dragBlock(dragFromS_, dragFromT_, s0, t0, s1, t1);
    const int ds = hoverS_ - dragFromS_, dt = hoverT_ - dragFromT_;
    const int ss = s - ds, st = t - dt;   // the source cell that would land here
    if (ss < s0 || ss > s1 || st < t0 || st > t1) return false;
    if (ss >= (int)sess.scenes.size() || !sess.scenes[(size_t)ss].hasClip[(size_t)st]) return false;
    return sess.tracks[(size_t)t].machine == sess.tracks[(size_t)st].machine;
}

void SceneGridView::cancelActiveDrag() {
    if (!dragActive_) return;
    dragCancelled_ = true;
    hoverS_ = hoverT_ = -1;
    repaint();
}

int SceneGridView::cellAt(juce::Point<int> pos, int& outT) const {
    if (singleRow_) { outT = -1; return -1; } // focus strip has no clip cells
    for (int s = 0; s < kScenes; ++s) {
        for (int t = 0; t < kTracks; ++t)
            if (cellR[s][t].contains(pos)) { outT = t; return s; }
    }
    outT = -1;
    return -1;
}

bool SceneGridView::isInterestedInDragSource(const SourceDetails& d) {
    return d.description == "sq4-cells" && d.sourceComponent == this;
}

void SceneGridView::itemDragMove(const SourceDetails& d) {
    int t = -1;
    const int s = cellAt(d.localPosition, t);
    if (s != hoverS_ || t != hoverT_) { hoverS_ = s; hoverT_ = t; repaint(); }
}

void SceneGridView::itemDragExit(const SourceDetails&) {
    if (hoverS_ >= 0) { hoverS_ = hoverT_ = -1; repaint(); }
}

void SceneGridView::itemDropped(const SourceDetails& d) {
    itemDragMove(d);
    const bool copy = juce::ModifierKeys::getCurrentModifiers().isAltDown();
    if (!dragCancelled_ && hoverS_ >= 0)
        dropCells(dragFromS_, dragFromT_, hoverS_, hoverT_, copy);
    dragActive_ = dragCancelled_ = false;
    dragFromS_ = dragFromT_ = hoverS_ = hoverT_ = -1;
    repaint();
}

// ---- mouse -----------------------------------------------------------------

void SceneGridView::mouseDown(const juce::MouseEvent& e) {
    const auto pos = e.getPosition();
    const bool right = e.mods.isPopupMenu();

    if (singleRow_) {
        // Launcher column: the back chip plus the scene cards' own controls
        // (launch / mute / stop, same as session), with the card body
        // retargeting the editor. No clip cells here.
        if (!right) {
            if (backChipR.contains(pos)) { if (onExitFocus) onExitFocus(); return; }
            for (int s = 0; s < kScenes; ++s) {
                if (sceneChordsR(s).contains(pos)) { sceneChordsClick(s); return; }
                if (railTrigger[s].contains(pos)) { railTriggerClick(s); return; }
                if (muteBtnR[s].contains(pos))    { sceneMute(s); return; }
                if (stopBtnR[s].contains(pos))    { sceneStop(s); return; }
                if (railChip[s].contains(pos))    { if (onRailScene) onRailScene(s); return; }
            }
        }
        return;
    }

    const auto& scenes = proc.conductor().session().scenes;

    for (int s = 0; s < kScenes; ++s) {
        if (!right && sceneChordsR(s).contains(pos)) { sceneChordsClick(s); return; }
        if (launchBtn[s].contains(pos)) { sceneLaunch(s); return; }
        if (muteBtnR[s].contains(pos))  { sceneMute(s); return; }
        if (stopBtnR[s].contains(pos))  { sceneStop(s); return; }
        for (int t = 0; t < kTracks; ++t) {
            const bool hasClip = s < (int)scenes.size() && scenes[(size_t)s].hasClip[(size_t)t];
            // Right-click always falls through to cellRightClick below: it's
            // a no-op on filled cells and the only way to toggle pass-through
            // on empty ones, so the hover chips/affordance only claim plain
            // left-clicks.
            if (!right && hasClip && editGlyph[s][t].contains(pos)) { cellEditClick(s, t); return; }
            if (!right && trashGlyph[s][t].contains(pos) && hasClip) {
                selectCell(s, t);   // route through the selection verb: one undo
                selDelete();        // snapshot + machine-safe clearing, already tested
                return;
            }
            if (!right && !hasClip) {
                // Empty-cell + affordance: top-right 24x24 corner of the cell,
                // matching where paintEmptyCell draws the + (rf.getRight()-12,
                // rf.getY()+12, 9x9). Opens the device focused on this cell.
                const juce::Rectangle<int> addCorner {
                    cellR[s][t].getRight() - 24, cellR[s][t].getY(), 24, 24
                };
                if (addCorner.contains(pos)) { if (onEditClip) onEditClip(s, t); return; }
            }
            if (cellR[s][t].contains(pos)) {
                if (right) { cellRightClick(s, t); return; }
                // editing-concept decision 4: plain click launches AND anchors
                // (launch deferred to mouseUp so a drag can suppress it),
                // Cmd-click selects only, Shift-click extends the rectangle.
                const bool cmd = e.mods.isCommandDown(), shift = e.mods.isShiftDown();
                if (shift) extendSelection(s, t);
                else selectCell(s, t);
                pressedS_ = s; pressedT_ = t;
                pressedLaunch_ = !cmd && !shift;
                didDrag_ = false;
                return;
            }
        }
    }
}

void SceneGridView::mouseDrag(const juce::MouseEvent& e) {
    if (pressedS_ < 0 || didDrag_) return;
    if (e.getDistanceFromDragStart() < 4) return;   // click/drag threshold
    const auto& scenes = proc.conductor().session().scenes;
    if (pressedS_ >= (int)scenes.size() || !scenes[(size_t)pressedS_].hasClip[(size_t)pressedT_])
        return;                                      // only filled cells drag
    if (auto* c = juce::DragAndDropContainer::findParentDragContainerFor(this)) {
        if (!c->isDragAndDropActive()) {
            didDrag_ = true;
            dragActive_ = true;
            dragCancelled_ = false;
            dragFromS_ = pressedS_;
            dragFromT_ = pressedT_;
            hoverCell(-1, -1); // freeze-proof: block-drag owns the paint, not hover chips
            c->startDragging("sq4-cells", this);
        }
    }
}

void SceneGridView::mouseUp(const juce::MouseEvent&) {
    if (pressedS_ >= 0 && !didDrag_ && pressedLaunch_)
        cellClick(pressedS_, pressedT_);            // suppressed after a drag
    pressedS_ = pressedT_ = -1;
    didDrag_ = false;
}

void SceneGridView::hoverCell(int s, int t) {
    if (s == hoverCellS_ && t == hoverCellT_) return;
    hoverCellS_ = s; hoverCellT_ = t;
    repaint();
}

void SceneGridView::mouseMove(const juce::MouseEvent& e) {
    int t = -1;
    const int s = cellAt(e.getPosition(), t);
    // Web parity: cells and the scene-card controls show the pointing hand.
    bool clickable = s >= 0;
    if (!clickable)
        for (int i = 0; i < kScenes; ++i)
            if (launchBtn[i].contains(e.getPosition()) || muteBtnR[i].contains(e.getPosition())
                || stopBtnR[i].contains(e.getPosition())) { clickable = true; break; }
    setMouseCursor(clickable ? juce::MouseCursor::PointingHandCursor
                             : juce::MouseCursor::NormalCursor);
    hoverCell(s, t);
}

void SceneGridView::mouseExit(const juce::MouseEvent&) { hoverCell(-1, -1); }

// ---- layout ------------------------------------------------------------------

void SceneGridView::resized() {
    if (singleRow_) { layoutFocusStrip(); return; }
    for (int s = 0; s < kScenes; ++s) layoutRow(s);
}

void SceneGridView::layoutRow(int s) {
    // Rows stretch to fill the grid's height (9 px gaps), never below 73 px.
    const int rowH = juce::jmax(73, (getHeight() + 9) / kScenes - 9);
    const int y = s * (rowH + 9);
    constexpr int rowX = 0, sceneWidth = 218, cellWidth = 250;
    sceneCardR[s] = { rowX, y, sceneWidth, rowH };
    for (int t = 0; t < kTracks; ++t)
        cellR[s][t] = { rowX + sceneWidth + 9 + t * (cellWidth + 9), y, cellWidth, rowH };

    // scene card internals (web SceneRow.tsx, card-relative): launch 32x32 at
    // (11,9); id column (num+name / status, split by paintSceneCard) at
    // x=51 w=99; mute/stop minis 22x22 at (155,14) and (180,14); dots+count
    // row along the bottom.
    const auto& card = sceneCardR[s];
    launchBtn[s] = { card.getX() + 11, card.getY() + 9, 32, 32 };
    idArea[s] = { card.getX() + 51, card.getY() + 12, 99, 27 };
    muteBtnR[s] = { card.getX() + 155, card.getY() + 14, 22, 22 };
    stopBtnR[s] = { card.getX() + 180, card.getY() + 14, 22, 22 };
    dotsArea[s] = { card.getX() + 10, card.getBottom() - 24, sceneWidth - 20, 16 };

    // clip cells: a 16x16 edit-glyph corner in the top-right, with the
    // trash-glyph the same size immediately to its left (4px gap).
    for (int t = 0; t < kTracks; ++t) {
        editGlyph[s][t] = { cellR[s][t].getRight() - 22, cellR[s][t].getY() + 6, 16, 16 };
        trashGlyph[s][t] = { editGlyph[s][t].getX() - 4 - 16, editGlyph[s][t].getY(), 16, 16 };
    }
}

// Launcher column: the session grid's lead column, stacked — a "< SESSION"
// back chip on top, then the same 218-wide scene cards at the same 73/82
// pitch, so focus mode reads as the session layout with the clip grid
// swapped for a device (web parity: .sq-launcher stacking SceneCard).
// railTrigger/railChip stay the rail's contract: the trigger is the card's
// launch button, the chip is the card body that retargets the editor.
void SceneGridView::layoutFocusStrip() {
    constexpr int cardW = 218, cardH = 73, pitch = 82, backH = 26, gap = 8;
    backChipR = { 0, 0, cardW, backH };
    const int top = backH + gap;
    for (int s = 0; s < kScenes; ++s) {
        sceneCardR[s] = { 0, top + s * pitch, cardW, cardH };
        const auto& card = sceneCardR[s];
        // Card internals: identical offsets to layoutRow, so the two views
        // paint the same card.
        launchBtn[s] = { card.getX() + 11, card.getY() + 9, 32, 32 };
        idArea[s] = { card.getX() + 51, card.getY() + 12, 99, 27 };
        muteBtnR[s] = { card.getX() + 155, card.getY() + 14, 22, 22 };
        stopBtnR[s] = { card.getX() + 180, card.getY() + 14, 22, 22 };
        dotsArea[s] = { card.getX() + 10, card.getBottom() - 24, cardW - 20, 16 };

        railTrigger[s] = launchBtn[s];
        railChip[s] = { launchBtn[s].getRight() + 4, card.getY(),
                        juce::jmax(1, muteBtnR[s].getX() - launchBtn[s].getRight() - 8), cardH };
    }
}

// ---- animation ---------------------------------------------------------------

// The grid owns most of the editor surface, so a 30 Hz full repaint is the
// plugin's biggest idle cost. Everything paint() reads goes into a hash;
// nothing repaints until that hash moves. The exception is the handful of
// cells and cards that carry a time-driven pulse (qpulse/stopPulse) — those
// keep repainting, but only over their own rectangles.
juce::uint32 SceneGridView::paintSignature(juce::RectangleList<int>& animate) const {
    const auto& cond = proc.conductor();
    const auto& sess = cond.session();

    juce::uint32 sig = 17;
    auto mix = [&sig](int v) { sig = sig * 31u + (juce::uint32)v + 2u; };
    const auto revision = proc.sessionContentRevision();
    mix((int)(revision & 0xffffffffu));
    mix((int)(revision >> 32));

    mix(singleRow_ ? 1 : 0); mix(singleRowScene_); mix(focusTrack_);
    mix(hoverCellS_); mix(hoverCellT_);
    mix(selAnchorS_); mix(selAnchorT_); mix(selHeadS_); mix(selHeadT_);
    mix(dragActive_ ? 1 : 0); mix(dragCancelled_ ? 1 : 0);
    mix(dragFromS_); mix(dragFromT_); mix(hoverS_); mix(hoverT_);

    mix((int)sess.scenes.size());
    mix((int)sess.tracks.size());
    const int nScenes = juce::jmin(kScenes, (int)sess.scenes.size());
    const int nTracks = juce::jmin(kTracks, (int)sess.tracks.size());

    for (int t = 0; t < nTracks; ++t) {
        const auto& tr = sess.tracks[(size_t)t];
        mix((int)tr.machine);
        mix((int)(tr.color & 0xffffu));
        mix((int)(tr.color >> 16));
        mix(cond.ownerOf(t));
        mix(cond.queueOf(t));
        mix(cond.trackAudible(t) ? 1 : 0);
        mix(proc.trackStep[t].load());   // eq-icon phase + progress bar
        mix(proc.trackBar[t].load());
    }

    for (int s = 0; s < nScenes; ++s) {
        const auto& sc = sess.scenes[(size_t)s];
        mix(cond.sceneMuted(s) ? 1 : 0);
        bool cardPulse = false;
        for (int t = 0; t < nTracks; ++t) {
            const bool has = t < (int)sc.hasClip.size() && sc.hasClip[(size_t)t];
            mix(has ? 1 : 0);
            mix(isPassThrough(s, t) ? 1 : 0);
            const bool live = cond.ownerOf(t) == s;
            const bool queued = cond.queueOf(t) == s;
            if (queued) cardPulse = true;             // the card's launch icon pulses
            // Live glow rings, queued ring and stopping dashes are all
            // time-driven; the glow is drawn 3px outside the cell.
            if (has && (live || queued) && !singleRow_)
                animate.add(cellR[s][t].expanded(4));
        }
        if (cardPulse) animate.add(sceneCardR[s]);
    }
    return sig;
}

void SceneGridView::timerCallback() {
    juce::RectangleList<int> animate;
    const juce::uint32 sig = paintSignature(animate);
    if (sig != lastSig_) { lastSig_ = sig; repaint(); return; }
    for (const auto& r : animate) repaint(r);
}

// ---- paint -------------------------------------------------------------------

void SceneGridView::paint(juce::Graphics& g) {
    if (singleRow_) { paintFocusStrip(g); return; }
    for (int s = 0; s < kScenes; ++s) {
        if (g.clipRegionIntersects(sceneCardR[s])) paintSceneCard(g, s);
        for (int t = 0; t < kTracks; ++t)
            if (g.clipRegionIntersects(cellR[s][t].expanded(4))) paintCell(g, s, t);
    }
}

// The document revision covers clip names, lengths, bytes, arp settings,
// scene names, colours and machine changes without decoding notes each frame.
// Launcher state remains separate because transport does not edit the document.
std::array<int, 20> SceneGridView::cacheKey(int s, int t) const {
    const auto& cond = proc.conductor();
    const auto revision = proc.sessionContentRevision();
    std::array<int, 20> key { (int)(revision & 0xffffffffu), (int)(revision >> 32),
                              (int)cond.sceneMuted(s) };
    size_t next = 3;
    auto track = [&](int i) {
        key[next++] = cond.ownerOf(i) == s;
        key[next++] = cond.queueOf(i) == s;
        key[next++] = cellStopping(s, i);
        key[next++] = cellAudible(s, i);
    };
    if (t < 0) {
        for (int i = 0; i < kTracks; ++i) track(i);
    } else {
        track(t);
        key[next++] = hoverCellS_ == s && hoverCellT_ == t;
    }
    return key;
}

void SceneGridView::paintCached(juce::Graphics& g, PaintCache& cache,
                               juce::Rectangle<int> bounds, int s, int t) {
    const float physicalScale = g.getInternalContext().getPhysicalPixelScaleFactor();
    const float scale = std::isfinite(physicalScale) && physicalScale > 0.0f ? physicalScale : 1.0f;
    auto key = cacheKey(s, t);
    if (!cache.image.isValid() || cache.bounds != bounds || cache.scale != scale || cache.key != key) {
        cache.key = std::move(key);
        cache.bounds = bounds;
        cache.scale = scale;
        cache.image = juce::Image(juce::Image::ARGB, juce::jmax(1, (int)std::ceil(bounds.getWidth() * scale)),
                                  juce::jmax(1, (int)std::ceil(bounds.getHeight() * scale)), true);
        juce::Graphics layer(cache.image);
        layer.addTransform(juce::AffineTransform::translation(-(float)bounds.getX(), -(float)bounds.getY()).scaled(scale));
        cachePainting_ = true;
        if (t < 0) paintSceneCardBody(layer, s);
        else if (proc.conductor().session().scenes[(size_t)s].hasClip[(size_t)t]) paintFilledCell(layer, s, t);
        else paintEmptyCell(layer, s, t);
        cachePainting_ = false;
        ++cacheBuildCount_;
    }
    juce::Graphics::ScopedSaveState save(g);
    g.setImageResamplingQuality(juce::Graphics::lowResamplingQuality);
    g.setColour(juce::Colours::white);
    g.drawImageTransformed(cache.image, juce::AffineTransform::scale(1.0f / scale).translated((float)bounds.getX(), (float)bounds.getY()));
}

void SceneGridView::paintSceneCard(juce::Graphics& g, int s) {
    paintCached(g, cardCache_[s], sceneCardR[s], s, -1);
    for (int t = 0; t < kTracks; ++t) {
        if (proc.conductor().queueOf(t) == s) {
            g.setColour(col::text.withAlpha(qpulse()));
            g.fillPath(iconPlay(launchBtn[s].toFloat().withSizeKeepingCentre(8.0f, 10.0f)));
            break;
        }
    }
}

void SceneGridView::paintSceneCardBody(juce::Graphics& g, int s) {
    const auto& cond = proc.conductor();
    const auto& scenes = cond.session().scenes;
    const auto& tracks = cond.session().tracks;
    const auto& sc = scenes[(size_t)s];

    int clipTracks = 0, owned = 0;
    bool queued = false;
    for (int t = 0; t < kTracks; ++t) {
        if (sc.hasClip[(size_t)t]) {
            clipTracks++;
            if (cond.ownerOf(t) == s) owned++;
        }
        if (cond.queueOf(t) == s) queued = true;
    }
    const bool muted = cond.sceneMuted(s);
    const bool liveAny = owned > 0;
    const bool full = liveAny && owned == clipTracks;
    const bool hot = liveAny && !muted;

    auto rf = sceneCardR[s].toFloat();
    g.setColour(hot ? col::panelHi : col::bg);
    g.fillRoundedRectangle(rf, 10.0f);
    g.setColour(col::line);
    g.drawRoundedRectangle(rf.reduced(0.5f), 10.0f, 1.0f);

    // Circular launch button: inverted ink when live, hairline outline when idle.
    const bool anyOwner = owned > 0;
    auto lb = launchBtn[s].toFloat();
    const float rad = juce::jmin(lb.getWidth(), lb.getHeight()) * 0.5f;
    g.setColour(hot ? col::text : col::bg);
    g.fillRoundedRectangle(lb, rad);
    g.setColour(hot ? col::text : col::controlLine);
    g.drawRoundedRectangle(lb.reduced(0.5f), rad, 1.0f);
    g.setColour(queued ? col::text.withAlpha(qpulse()) : hot ? col::bg : col::textHint);
    if (!queued) g.fillPath(iconPlay(launchBtn[s].toFloat().withSizeKeepingCentre(7.5f, 9.0f).translated(1.0f, 0.0f)));

    // num + name / status
    auto id = idArea[s];
    auto nameRow = id.removeFromTop(id.getHeight() / 2);
    g.setColour(col::textDim);
    g.setFont(monoFont(8.0f));
    g.drawText(juce::String(s + 1).paddedLeft('0', 2), nameRow.removeFromLeft(18), juce::Justification::centredLeft);
    g.setColour(col::text);
    g.setFont(dispFont(10.5f));
    drawSpaced(g, juce::String(sc.name), nameRow, 1.8f);

    juce::String status;
    juce::Colour statusColour = col::textDim;
    if (muted && liveAny)      { status = juce::String::fromUTF8("LIVE \xc2\xb7 MUTED"); statusColour = col::textHint; }
    else if (muted)            { status = "MUTED"; statusColour = col::textHint; }
    else if (queued)           { status = "QUEUED"; statusColour = col::text; }
    else if (full)             { status = "LIVE"; statusColour = col::text; }
    else if (liveAny)          { status = "LIVE " + juce::String(owned) + "/" + juce::String(clipTracks); statusColour = col::text; }
    else                       { status = "READY"; statusColour = col::textDim; }
    g.setColour(statusColour);
    g.setFont(monoFont(7.0f));
    drawSpaced(g, status, id, 1.4f);

    // Minimal M / ■ buttons
    auto drawToggle = [&](juce::Rectangle<int> r, const char* txt, bool on) {
        auto rf2 = r.toFloat();
        g.setColour(on ? col::text : col::bg);
        g.fillRoundedRectangle(rf2, 6.0f);
        g.setColour(on ? col::text : col::controlLine);
        g.drawRoundedRectangle(rf2.reduced(0.5f), 6.0f, 1.0f);
        g.setColour(on ? col::bg : col::textDim);
        g.setFont(monoFont(9.0f));
        g.drawText(txt, r, juce::Justification::centred);
    };
    drawToggle(muteBtnR[s], "M", muted);
    {
        auto rf2 = stopBtnR[s].toFloat();
        g.setColour(col::bg);
        g.fillRoundedRectangle(rf2, 6.0f);
        g.setColour(col::controlLine);
        g.drawRoundedRectangle(rf2.reduced(0.5f), 6.0f, 1.0f);
        g.setColour(col::textDim);
        g.fillPath(iconStop(stopBtnR[s].toFloat().withSizeKeepingCentre(7.0f, 7.0f)));
    }

    // Minimal track status bars (8x2px) + scene chords chip / clip count
    auto dr = dotsArea[s];
    for (int t = 0; t < kTracks; ++t) {
        auto d = dr.removeFromLeft(9).withSizeKeepingCentre(8, 2);
        dr.removeFromLeft(5);
        const bool has = t < (int)tracks.size() && sc.hasClip[(size_t)t];
        const juce::Colour tc = has ? minimalTrackColour(tracks[(size_t)t].color) : col::textDim;
        const bool lit = has && cellAudible(s, t);
        g.setColour(!has ? juce::Colours::white.withAlpha(0.06f)
                         : lit ? tc : juce::Colours::white.withAlpha(0.22f));
        g.fillRect(d.toFloat());
    }
    const auto chip = sceneChordsR(s);
    if (!chip.isEmpty()) {
        const auto chords = cond.sceneChordTracks(s);
        const auto& a = sc.clips[(size_t)chords[0]].arp;
        const auto cf = chip.toFloat();
        g.setColour(col::bg); g.fillRoundedRectangle(cf, 4.0f);
        g.setColour(col::line); g.drawRoundedRectangle(cf.reduced(0.5f), 4.0f, 1.0f);
        auto inner = chip.reduced(6, 0);
        const auto keyText = ProgressionBrowserView::pitchName(a.chordKey);
        g.setFont(monoFont(8.0f, true)); g.setColour(col::text);
        const int keyW = (int)std::ceil(juce::GlyphArrangement::getStringWidth(g.getCurrentFont(), keyText)) + 6;
        g.drawText(keyText, inner.removeFromLeft(keyW), juce::Justification::centredLeft);
        const int preset = fable::progressionIndex(a.chordList, a.chordCount, a.chordKey);
        juce::String name;
        if (preset >= 0) name = juce::String::fromUTF8(fable::progressions()[(size_t)preset].name);
        else for (int i = 0; i < a.chordCount; ++i) name << (i ? " " : "") << ProgressionBrowserView::chordName(a.chordList[(size_t)i]);
        g.setFont(monoFont(8.0f)); g.setColour(col::textHint);
        g.drawText(name, inner, juce::Justification::centredLeft, true);
        return;
    }
    g.setColour(col::textDim);
    g.setFont(monoFont(7.0f));
    juce::String cnt = juce::String(clipTracks) + (clipTracks == 1 ? " CLIP" : " CLIPS");
    g.drawText(cnt, dr, juce::Justification::centredRight);
}

juce::Rectangle<int> SceneGridView::sceneChordsR(int s) const {
    if (s < 0 || s >= kScenes || s >= (int)proc.conductor().session().scenes.size()
        || proc.conductor().sceneChordTracks(s).empty()) return {};
    // Right of the four 9+6 px dots.
    return dotsArea[s].withTrimmedLeft(kTracks * 15 + 4).reduced(0, 1);
}

void SceneGridView::paintCell(juce::Graphics& g, int s, int t) {
    const auto& scenes = proc.conductor().session().scenes;
    // The 1.5px live border extends beyond the cell's half-pixel inset.
    // Keep its antialiasing fringe inside the image without changing layout.
    paintCached(g, cellCache_[s][t], cellR[s][t].expanded(1), s, t);
    if (scenes[(size_t)s].hasClip[(size_t)t]) {
        animationOnly_ = true;
        paintFilledCell(g, s, t);
        animationOnly_ = false;
    }

    auto rf = cellR[s][t].toFloat().reduced(0.5f);
    // Compatible drop target during a drag: soft fill + violet ring.
    if (dropHighlight(s, t)) {
        g.setColour(col::acF.withAlpha(0.12f));
        g.fillRoundedRectangle(rf, 10.0f);
        g.setColour(col::acF.withAlpha(0.9f));
        g.drawRoundedRectangle(rf.reduced(1.0f), 9.0f, 1.6f);
    }
    // Selection outline — violet (col::acF), inset, so it reads apart from the
    // solid track-colour live border and the pulsing queued/stopping rings.
    if (cellSelected(s, t)) {
        g.setColour(col::acF);
        g.drawRoundedRectangle(rf.reduced(2.0f), 8.0f, 1.8f);
    }
}

void SceneGridView::paintEmptyCell(juce::Graphics& g, int s, int t) {
    const auto& tracks = proc.conductor().session().tracks;
    const juce::Colour tc = minimalTrackColour(tracks[(size_t)t].color);
    const bool pass = isPassThrough(s, t);

    auto rf = cellR[s][t].toFloat().reduced(0.5f);
    g.setColour(col::bg);
    g.fillRoundedRectangle(rf, 8.0f);
    g.setColour(pass ? tc.withAlpha(0.24f) : col::line);
    g.drawRoundedRectangle(rf, 8.0f, 1.0f);

    const auto centre = cellR[s][t].toFloat().getCentre();
    if (pass) {
        g.setColour(tc.withAlpha(0.65f));
        g.drawEllipse(juce::Rectangle<float>(6.0f, 6.0f).withCentre(centre), 1.0f);
    } else {
        g.setColour(juce::Colours::white.withAlpha(0.14f));
        g.fillRect(juce::Rectangle<float>(10.0f, 1.0f).withCentre(centre));
    }

    if (hoverCellS_ == s && hoverCellT_ == t) {
        g.setColour(col::textHint);
        g.fillPath(iconPlus(juce::Rectangle<float>(9.0f, 9.0f)
            .withCentre({ rf.getRight() - 12.0f, rf.getY() + 12.0f })));
    }
}

void SceneGridView::paintFilledCell(juce::Graphics& g, int s, int t) {
    const auto& cond = proc.conductor();
    const auto& tracks = cond.session().tracks;
    const auto& sc = cond.session().scenes[(size_t)s];
    const auto& clip = sc.clips[(size_t)t];
    const juce::Colour tc = minimalTrackColour(tracks[(size_t)t].color);

    const bool live = cond.ownerOf(t) == s;
    const bool queued = cond.queueOf(t) == s;
    const bool stopping = cellStopping(s, t);
    const bool muted = live && !cellAudible(s, t);

    auto full = cellR[s][t];
    auto rf = full.toFloat().reduced(0.5f);
    if (!animationOnly_) {
        g.setColour(live && !stopping ? col::panelHi : col::bg);
        g.fillRoundedRectangle(rf, 8.0f);
        g.setColour(col::line);
        g.drawRoundedRectangle(rf, 8.0f, 1.0f);
        if (live && !stopping) {
            g.setColour(tc);
            g.fillRect(rf.getX() + 7.0f, rf.getY() + 0.5f, rf.getWidth() - 14.0f, 1.2f);
        }
    }
    const float bodyAlpha = muted ? 0.35f : 1.0f;

    auto head = juce::Rectangle<int>(full.getX() + 10, full.getY() + 9, full.getWidth() - 20, 15);

    auto iconArea = head.removeFromLeft(11);
    if (!cachePainting_ && stopping) {
        g.setColour(col::acB.withAlpha(0.65f + stopPulse() * 0.35f));
        g.fillPath(iconStop(iconArea.toFloat().withSizeKeepingCentre(7.0f, 7.0f)));
    } else if (!animationOnly_) {
        auto dot = iconArea.toFloat().withSizeKeepingCentre(5.0f, 5.0f);
        if (live) {
            g.setColour(tc.withAlpha(bodyAlpha));
            g.fillEllipse(dot);
        } else {
            g.setColour(col::controlLine);
            g.drawEllipse(dot, 1.0f);
        }
    }
    head.removeFromLeft(5);

    if (!animationOnly_) {
        // "{bars}B" chip on the right — a bordered pill like the web .sq-cell-len,
        // not bare text.
        {
            const juce::String chipTxt = clip.hasArp && clip.arp.enabled ? "ARP" : juce::String(clip.bars) + " BAR";
            const auto chipFont = monoFont(7.5f);
            const int w = (int)std::ceil(juce::GlyphArrangement::getStringWidth(chipFont, chipTxt)) + 4;
            auto chip = head.removeFromRight(w).withSizeKeepingCentre(w, 13);
            g.setColour(col::textDim.withAlpha(bodyAlpha));
            g.setFont(chipFont);
            g.drawText(chipTxt, chip, juce::Justification::centredRight);
        }
        head.removeFromRight(6);

        g.setColour((live ? col::text : col::textHint).withAlpha(bodyAlpha));
        g.setFont(monoFont(9.5f));
        g.drawText(juce::String(clip.name), head, juce::Justification::centredLeft);

        auto stepsArea = juce::Rectangle<int>(full.getX() + 10, full.getY() + 31, full.getWidth() - 20, full.getHeight() - 53);
        const float barScale = (float)stepsArea.getHeight() / 20.0f;
        if (!clip.bytes.empty()) {
            auto steps = fable::sqPreviewSteps(tracks[(size_t)t].machine, clip.bytes.data());
            if (clip.hasArp && clip.arp.enabled) {
                const auto arp = fable::compileClipArp(clip.arp);
                for (int i = 0; i < 16; ++i)
                    steps[(size_t)i] = { juce::jlimit(4, 19, (int)std::lround(5 + (arp.notes[i] % 24) * .6)), arp.notes[i] >= 0 && arp.hits[i] };
            }
            const float bw = static_cast<float>(stepsArea.getWidth()) / static_cast<float>(fable::SQ_STEPS_PER_BAR);
            for (int i = 0; i < fable::SQ_STEPS_PER_BAR; ++i) {
                const auto& sb = steps[(size_t)i];
                const float bh = sb.on ? (float)juce::jlimit(2, 20, sb.h) * barScale : 1.0f;
                juce::Rectangle<float> bar(static_cast<float>(stepsArea.getX()) + static_cast<float>(i) * bw + 1.5f,
                                            static_cast<float>(stepsArea.getBottom()) - bh,
                                            juce::jmax(1.0f, bw - 3.0f), bh);
                g.setColour(sb.on ? (live ? tc.withAlpha(bodyAlpha) : juce::Colours::white.withAlpha(0.28f * bodyAlpha))
                                  : juce::Colours::white.withAlpha(0.08f * bodyAlpha));
                g.fillRoundedRectangle(bar, 1.0f);
            }
        }
    }
    auto progress = juce::Rectangle<int>(full.getX() + 10, full.getBottom() - 14, full.getWidth() - 20, 1);
    if (!animationOnly_) {
        g.setColour(juce::Colours::white.withAlpha(0.06f));
        g.fillRect(progress.toFloat());
    }
    if (!cachePainting_ && live && clip.bars > 0) {
        const int bar = proc.trackBar[t].load();
        const int step = proc.trackStep[t].load();
        if (bar >= 0 && step >= 0) {
            const int totalSteps = (clip.hasArp && clip.arp.enabled ? 1 : clip.bars) * fable::SQ_STEPS_PER_BAR;
            const int pos = ((bar * fable::SQ_STEPS_PER_BAR + step) % totalSteps + totalSteps) % totalSteps;
            const float frac = juce::jlimit(0.0f, 1.0f, (float)pos / (float)totalSteps);
            auto lit = progress.toFloat().withWidth(static_cast<float>(progress.getWidth()) * frac).withHeight(1.5f);
            g.setColour(tc);
            g.fillRect(lit);
        }
    }

    if (!animationOnly_) {
        // edit / delete chips — hover-revealed, like the web's .sq-cell-tools.
        if (hoverCellS_ == s && hoverCellT_ == t) {
            g.setColour(tc.withAlpha(0.90f));
            g.fillPath(iconPencil(editGlyph[s][t].toFloat().withSizeKeepingCentre(9.0f, 9.0f)));
            g.setColour(col::textDim);
            g.fillPath(iconTrash(trashGlyph[s][t].toFloat().withSizeKeepingCentre(8.0f, 9.0f)));
        }
    }
    if (!cachePainting_ && queued) {
        g.setColour(tc.withAlpha(qpulse()));
        g.drawRoundedRectangle(rf.reduced(2.5f), 6.0f, 1.0f);
    }
    if (!cachePainting_ && stopping) {
        const float pulse = stopPulse();
        const auto inset = rf.reduced(1.0f + pulse * 4.0f);
        juce::Path outline, dashed;
        outline.addRoundedRectangle(inset, juce::jmax(4.0f, 9.0f - pulse * 4.0f));
        const float dashes[] = { 5.0f, 3.0f };
        juce::PathStrokeType(1.6f).createDashedStroke(dashed, outline, dashes, 2);
        g.setColour(col::acB.withAlpha(0.45f + pulse * 0.5f));
        g.fillPath(dashed);
        g.setFont(monoFont(7.0f, true));
        g.drawText("STOPPING", full.reduced(9, 7).removeFromBottom(12),
                   juce::Justification::centredRight);
    }
    if (!animationOnly_ && muted) {
        g.setColour(col::textHint);
        g.setFont(monoFont(7.0f));
        drawSpaced(g, "MUTED", { full.getRight() - 60, full.getY() + 5, 40, 10 }, 1.4f, juce::Justification::right);
    }
}

void SceneGridView::paintFocusStrip(juce::Graphics& g) {
    auto rf = backChipR.toFloat();
    g.setColour(col::bg);
    g.fillRoundedRectangle(rf, 8.0f);
    g.setColour(col::controlLine);
    g.drawRoundedRectangle(rf.reduced(0.5f), 8.0f, 1.0f);
    g.setColour(col::text);
    g.setFont(dispFont(9.5f));
    drawSpaced(g, "< SESSION", backChipR.reduced(12, 0), 1.8f);

    paintRail(g);
}

// Playhead through the focused track's clip, from the device's own step/bar
// acks (proc.trackStep/trackBar — the web's pos[track]) rather than a
// free-running animation, so the fill cannot drift from what is sounding.
float SceneGridView::railProgress(int scene) const {
    if (focusTrack_ < 0 || focusTrack_ >= kTracks) return -1.0f;
    if (proc.conductor().ownerOf(focusTrack_) != scene) return -1.0f;
    const int step = proc.trackStep[focusTrack_].load();
    const int bar = proc.trackBar[focusTrack_].load();
    if (step < 0) return -1.0f;
    const auto& scenes = proc.conductor().session().scenes;
    if (scene < 0 || scene >= (int)scenes.size() || !scenes[(size_t)scene].hasClip[(size_t)focusTrack_])
        return -1.0f;
    const auto& clip = scenes[(size_t)scene].clips[(size_t)focusTrack_];
    const int bars = clip.hasArp && clip.arp.enabled ? 1 : juce::jmax(1, clip.bars);
    const float done = (float)(juce::jmax(0, bar) * fable::SQ_STEPS_PER_BAR + step + 1);
    return juce::jlimit(0.0f, 1.0f, done / (float)(bars * fable::SQ_STEPS_PER_BAR));
}

void SceneGridView::paintRail(juce::Graphics& g) {
    for (int s = 0; s < kScenes; ++s) {
        // The same card the session grid draws — one painter, so the two
        // views cannot drift.
        if (!g.clipRegionIntersects(sceneCardR[s])) continue;
        paintSceneCard(g, s);

        auto r = sceneCardR[s].toFloat();
        // The retargeted scene is ringed (web: .sq-scene-card.active).
        if (s == singleRowScene_) {
            g.setColour(col::text);
            g.drawRoundedRectangle(r.reduced(0.5f), 10.0f, 1.2f);
        }

        const float progress = railProgress(s);
        if (progress >= 0.0f) {
            const auto& tracks = proc.conductor().session().tracks;
            const juce::Colour tc = (focusTrack_ >= 0 && focusTrack_ < (int)tracks.size())
                ? minimalTrackColour(tracks[(size_t)focusTrack_].color) : col::text;
            g.setColour(tc);
            g.fillRect(juce::Rectangle<float>(r.getX() + 1.0f, r.getBottom() - 2.0f,
                                              (r.getWidth() - 2.0f) * progress, 1.5f));
        }
    }
}

} // namespace fui
