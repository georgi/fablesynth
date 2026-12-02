#include "KitMixPanel.h"
#include "../../ui/Theme.h"
#include "../dsp/DrumParams.h"

#include <atomic>
#include <cmath>
#include <numeric>

namespace fui {
namespace am = fable::automix;

SideChainInfo drumSideChain(const DrumUiModel& model, bool hosted, const std::vector<std::string>& trackNames) {
    SideChainInfo info { fable::DRUM_SC_SOURCES, hosted, {} };
    for (int i = 0; i < 16; ++i) {
        const auto n = juce::String(i + 1).paddedLeft('0', 2);
        info.labels[("PAD " + n).toStdString()] = n + " " + model.padName(i);
    }
    if (hosted)
        for (const auto& [key, label] : trackKeyLabels(trackNames)) info.labels[key] = label;
    return info;
}

// ===================== KitMixLearner =====================
// Background worker: drains all 16 lock-free PadCaptureTaps off the message
// thread, runs 50%-overlapping Hann FFTs + Gauss-Newton kit fit, publishes result.
class KitMixLearner::Worker : public juce::Thread {
public:
    Worker(std::array<const fable::PadCaptureTap*, kPads> taps,
           std::array<uint64_t, kPads> startCursors,
           double sr, std::vector<double> lvl, std::string refId, double amt, double startedMs)
        : juce::Thread("FableKitMix"),
          taps_(taps), cursors_(startCursors), lvl_(std::move(lvl)),
          refId_(std::move(refId)), amount_(amt), startedMs_(startedMs),
          capture_(sr, kPads), chunk_((size_t)kBlock) {
        for (auto& p : pending_) p.reserve((size_t)kBlock * 4);
        minCursor.store(startCursors[0], std::memory_order_relaxed);
    }

    std::atomic<double> progress { 0.0 };
    std::atomic<uint64_t> minCursor { 0 };
    std::atomic<bool> finished { false };
    std::atomic<bool> stopRequested { false };
    std::atomic<bool> finishOnStop { true };
    juce::WaitableEvent wakeEvent;
    juce::WaitableEvent drainedEvent;

    // Populated by worker before finished=true; read on message thread after join/acquire.
    bool hasResult = false;
    std::vector<am::Bands> resultBands;
    std::optional<am::KitMixFit> resultFit;
    std::string fittedRef;
    double fittedAmount = 0.0;

private:
    void drainOnce() {
        uint64_t minC = ~uint64_t(0);
        for (int i = 0; i < kPads; ++i) {
            const auto* tap = taps_[(size_t)i];
            if (!tap) continue;
            auto& pending = pending_[(size_t)i];
            for (;;) {
                const int got = tap->pull(cursors_[(size_t)i], chunk_.data(), nullptr, kBlock);
                if (got <= 0) break;
                pending.insert(pending.end(), chunk_.begin(), chunk_.begin() + got);
            }
            minC = std::min(minC, cursors_[(size_t)i]);
            // 50% COLA overlap: advance by kHop = kBlock / 2 per frame.
            size_t at = 0;
            while (pending.size() - at >= (size_t)kBlock) {
                const int frames = (++blocks_[(size_t)i] + 1) * kHop - 1;
                capture_.add(i, pending.data() + at, kBlock, frames, kHop);
                at += (size_t)kHop;
            }
            if (at > 0) pending.erase(pending.begin(), pending.begin() + (long)at);
        }
        if (minC != ~uint64_t(0))
            minCursor.store(minC, std::memory_order_relaxed);
    }

    void finalize() {
        if (capture_.seconds() >= 2.0) {
            resultBands = capture_.meanBands();
            fittedRef = refId_;
            fittedAmount = amount_;
            resultFit = am::fitKitMix(resultBands, lvl_, am::referenceById(refId_), amount_);
            hasResult = true;
        }
    }

    void run() override {
        while (!threadShouldExit()) {
            const bool stopping = stopRequested.load(std::memory_order_acquire);
            if (stopping && !finishOnStop.load(std::memory_order_acquire)) {
                finished.store(true, std::memory_order_release);
                drainedEvent.signal();
                return;
            }
            drainOnce();
            const double sec = capture_.seconds();
            progress.store(std::min(1.0, sec / kLearnSeconds), std::memory_order_relaxed);
            drainedEvent.signal();

            if (sec >= kLearnSeconds
                || juce::Time::getMillisecondCounterHiRes() - startedMs_ > kTimeoutSeconds * 1000.0
                || stopping) {
                finalize();
                finished.store(true, std::memory_order_release);
                drainedEvent.signal();
                return;
            }
            wakeEvent.wait(15);
        }
    }

    std::array<const fable::PadCaptureTap*, kPads> taps_{};
    std::array<uint64_t, kPads> cursors_{};
    std::vector<double> lvl_;
    std::string refId_;
    double amount_;
    double startedMs_;
    am::KitCapture capture_;
    std::vector<float> chunk_;
    std::array<std::vector<float>, kPads> pending_;
    std::array<int, kPads> blocks_{};
};

KitMixLearner::KitMixLearner(DrumUiModel& model) : model_(model), params_(model.parameters()) {}
KitMixLearner::~KitMixLearner() {
    stopInternal(false);
}

void KitMixLearner::learn() {
    if (learning_) { stop(); return; }
    if (!model_.padCapture(0)) return;
    lvl_.clear();
    for (int i = 0; i < kPads; ++i) lvl_.push_back(readParam(params_, lvl(i)));
    model_.setPadCapture(true);
    std::array<const fable::PadCaptureTap*, kPads> taps{};
    std::array<uint64_t, kPads> cursors{};
    for (int i = 0; i < kPads; ++i) {
        taps[(size_t)i] = model_.padCapture(i);
        cursors[(size_t)i] = taps[(size_t)i] ? taps[(size_t)i]->frames() : 0;
    }
    progress_ = 0;
    learning_ = true;
    worker_ = std::make_unique<Worker>(taps, cursors, model_.analysisSampleRate(),
                                       lvl_, reference_, amount_,
                                       juce::Time::getMillisecondCounterHiRes());
    worker_->startThread();
}

void KitMixLearner::adoptWorkerResult() {
    if (!worker_ || !worker_->hasResult) return;
    bands_ = std::move(worker_->resultBands);
    learnedLvl_ = lvl_;
    learned_ = true;
    if (worker_->fittedRef == reference_ && std::abs(worker_->fittedAmount - amount_) < 1e-12)
        fit_ = std::move(worker_->resultFit);
    else
        refit();
}

void KitMixLearner::poll() {
    if (!learning_ || !worker_) return;
    worker_->wakeEvent.signal();
    // Offline fast-render backpressure: never blocks in real-time 30 Hz UI,
    // keeps tight offline test loops from lapping PadCaptureTap.
    constexpr uint64_t kBackpressure = (uint64_t)fable::PadCaptureTap::kCapacity / 4;
    const auto* tap0 = model_.padCapture(0);
    while (tap0 && !worker_->finished.load(std::memory_order_acquire)) {
        const uint64_t head = tap0->frames();
        const uint64_t cur = worker_->minCursor.load(std::memory_order_relaxed);
        if (head <= cur || head - cur < kBackpressure) break;
        worker_->wakeEvent.signal();
        worker_->drainedEvent.wait(25);
    }
    progress_ = worker_->progress.load(std::memory_order_relaxed);
    if (worker_->finished.load(std::memory_order_acquire)) {
        if (!worker_->waitForThreadToExit(2000)) worker_->stopThread(1000);
        learning_ = false;
        progress_ = 0;
        model_.setPadCapture(false);
        adoptWorkerResult();
        worker_.reset();
    }
}

void KitMixLearner::stop() {
    stopInternal(true);
}

void KitMixLearner::stopInternal(bool finish) {
    if (!learning_ && !worker_) return;
    learning_ = false;
    progress_ = 0;
    if (worker_) {
        worker_->finishOnStop.store(finish, std::memory_order_release);
        worker_->stopRequested.store(true, std::memory_order_release);
        worker_->wakeEvent.signal();
        if (!worker_->waitForThreadToExit(5000))
            worker_->stopThread(1000);
        model_.setPadCapture(false);
        if (finish) adoptWorkerResult();
        worker_.reset();
    } else {
        model_.setPadCapture(false);
    }
}

void KitMixLearner::setReference(const std::string& r) { reference_ = r; refit(); }
void KitMixLearner::setAmount(double a) { amount_ = a; refit(); }
void KitMixLearner::refit() {
    fit_.reset();
    if (!learned_) return;
    if (auto fit = am::fitKitMix(bands_, learnedLvl_, am::referenceById(reference_), amount_)) fit_ = *fit;
}

void KitMixLearner::apply() {
    if (!canApply()) return;
    if (undo_.empty())
        for (int i = 0; i < kPads; ++i) undo_.push_back(readParam(params_, lvl(i)));
    // The fit is relative to the levels heard while learning.
    for (int i = 0; i < kPads; ++i) {
        const auto& level = fit_->levels[(size_t)i];
        writeParam(params_, lvl(i), (float)(level ? *level : learnedLvl_[(size_t)i]));
    }
}
void KitMixLearner::undo() {
    for (size_t i = 0; i < undo_.size(); ++i) writeParam(params_, lvl((int)i), undo_[i]);
    undo_.clear();
}

juce::String KitMixLearner::status() const {
    if (learning_) return "LISTENING " + juce::String((int)am::jsRound(progress_ * 100)) + "%";
    if (fit_) return "ERROR " + toFixed(fit_->errorBefore, 1) + juce::String::fromUTF8(" → ")
                     + toFixed(fit_->errorAfter, 1) + " dB";
    return learned_ ? "NEEDS TWO SOUNDING PADS" : "PLAY THE KIT, THEN LEARN";
}
juce::String KitMixLearner::learnLabel() const { return learning_ ? "STOP" : learned_ ? "RELEARN" : "LEARN"; }

// ===================== KitMixPanel =====================
KitMixPanel::KitMixPanel(DrumUiModel& model)
    : model_(model), learner_(model),
      liveTick_(*this, LiveSpectrum::kHz, [this] { updateLiveSpectrum(juce::Time::getMillisecondCounterHiRes()); },
                [this] { live_.clear(); }) {
    setName("KIT MIX");
    for (size_t i = 0; i < am::EQ_REFERENCES.size(); ++i) reference_.addItem(juce::String::fromUTF8(am::EQ_REFERENCES[i].label), (int)i + 1);
    reference_.setColour(juce::ComboBox::backgroundColourId, juce::Colour(0xff0a0d14));
    reference_.setTitle("Kit mix reference");
    reference_.onChange = [this] {
        const int i = reference_.getSelectedId() - 1;
        if (i >= 0 && i < (int)am::EQ_REFERENCES.size()) learner_.setReference(am::EQ_REFERENCES[(size_t)i].id);
        refresh();
    };
    amount_.setValue(learner_.amount());
    amount_.setTitle("Kit mix amount");
    amount_.onChange = [this](double v) { learner_.setAmount(v); refresh(); };
    learn_.onClick = [this] { learner_.learn(); if (learner_.learning()) startTimerHz(30); refresh(); };
    apply_.onClick = [this] { learner_.apply(); refresh(); };
    undo_.onClick = [this] { learner_.undo(); refresh(); };
    for (auto* c : std::initializer_list<juce::Component*>{&reference_, &amount_, &learn_, &apply_, &undo_})
        addAndMakeVisible(c);
    refresh();
}
KitMixPanel::~KitMixPanel() { stopTimer(); }

void KitMixPanel::refresh() {
    const auto& ref = am::referenceById(learner_.reference());
    for (size_t i = 0; i < am::EQ_REFERENCES.size(); ++i)
        if (&am::EQ_REFERENCES[i] == &ref) reference_.setSelectedId((int)i + 1, juce::dontSendNotification);
    reference_.setTooltip(juce::String::fromUTF8(ref.hint));
    learn_.setButtonText(learner_.learnLabel());
    learn_.setEnabled(model_.padCapture(0) != nullptr);
    learn_.setProgress(learner_.learning() ? learner_.progress() : -1);
    apply_.setEnabled(learner_.canApply());
    undo_.setEnabled(learner_.canUndo());
    if (!learner_.learning()) stopTimer();
    repaint();
}
void KitMixPanel::timerCallback() {
    learner_.poll();
    refresh();
}

// The kit as it plays now (the kit output).
void KitMixPanel::updateLiveSpectrum(double nowMs) {
    if (live_.update(model_.liveSpectrumTap(-1), model_.analysisSampleRate(), nowMs)) repaint(plot_);
}

void KitMixPanel::resized() {
    auto r = getLocalBounds().reduced(12, 10);
    head_ = r.removeFromTop(24);
    r.removeFromTop(6);
    auto side = r.removeFromLeft(170);
    reference_.setBounds(side.removeFromTop(24));
    side.removeFromTop(8);
    amount_.setBounds(side.removeFromTop(20));
    side.removeFromTop(8);
    auto actions = side.removeFromTop(26);
    const int w = actions.getWidth() - 8;
    learn_.setBounds(actions.removeFromLeft(w * 13 / 33));
    actions.removeFromLeft(4);
    apply_.setBounds(actions.removeFromLeft(w * 10 / 33));
    actions.removeFromLeft(4);
    undo_.setBounds(actions);
    r.removeFromLeft(10);
    const int plotW = (r.getWidth() - 10) * 14 / 24;
    plot_ = r.removeFromLeft(plotW);
    r.removeFromLeft(10);
    pads_ = r;
}

void KitMixPanel::paint(juce::Graphics& g) {
    drawPanel(g, getLocalBounds().toFloat(), 9);
    g.setColour(col::text);
    g.setFont(dispFont(12));
    g.drawText("KIT MIX", head_.withWidth(90), juce::Justification::centredLeft);
    g.setColour(col::textDim);
    g.setFont(monoFont(8));
    g.drawText(learner_.status(), head_.withTrimmedLeft(96), juce::Justification::centredLeft);

    // Plot: target band, kit before and predicted after.
    drawDisplayBox(g, plot_.toFloat(), 8);
    const auto p = plot_.toFloat().reduced(6, 4);
    const float L = p.getX() + 16, R = p.getRight() - 4, T = p.getY() + 4, B = p.getBottom() - 12;
    const auto X = [&](double f) { return L + (float)(std::log(f / 25) / std::log(20000.0 / 25)) * (R - L); };
    const auto Y = [&](double d) { return T + (float)((18 - juce::jlimit(-30.0, 18.0, d)) / 48) * (B - T); };
    g.setFont(monoFont(7));
    for (double f : {100.0, 1000.0, 10000.0}) {
        g.setColour(col::textDim.withAlpha(.15f));
        g.drawLine(X(f), T, X(f), B, .8f);
        g.setColour(col::textDim);
        g.drawText(f >= 1000 ? juce::String((int)(f / 1000)) + "k" : juce::String((int)f),
                   juce::Rectangle<float>(X(f) - 20, B + 1, 40, 10), juce::Justification::centred);
    }
    const auto* fit = learner_.fit();
    const auto& ref = am::referenceById(learner_.reference());
    std::vector<double> target;
    if (fit) target = fit->target;
    else for (double f : am::BAND_HZ) target.push_back(am::referenceDb(ref, f));
    const auto line = [&](const std::vector<double>& ys) {
        juce::Path path;
        for (size_t i = 0; i < ys.size() && i < am::NUM_BANDS; ++i) {
            const float x = X(am::BAND_HZ[i]), y = Y(ys[i]);
            if (i) path.lineTo(x, y); else path.startNewSubPath(x, y);
        }
        return path;
    };
    // The kit as it plays now, aligned to the reference like the learned curves.
    if (live_.active()) {
        auto levels = live_.levels();
        const double offset = am::alignToReference(levels, ref).offset;
        for (auto& v : levels) v -= offset;
        juce::Graphics::ScopedSaveState save(g);
        g.reduceClipRegion(p.toNearestInt());
        LiveSpectrum::draw(g, LiveSpectrum::path(levels, X, Y, B), col::text, .09f, .35f);
    }
    juce::Path band;
    for (size_t i = 0; i < am::NUM_BANDS; ++i) {
        const float x = X(am::BAND_HZ[i]), y = Y(target[i] + 3);
        if (i) band.lineTo(x, y); else band.startNewSubPath(x, y);
    }
    for (size_t i = am::NUM_BANDS; i-- > 0;) band.lineTo(X(am::BAND_HZ[i]), Y(target[i] - 3));
    band.closeSubPath();
    g.setColour(col::acN.withAlpha(.1f));
    g.fillPath(band);
    {
        juce::Path dashed;
        const float dash[] = {2, 3};
        juce::PathStrokeType(1).createDashedStroke(dashed, band, dash, 2);
        g.setColour(col::acN.withAlpha(.35f));
        g.fillPath(dashed);
    }
    if (fit) {
        g.setColour(col::text);
        g.strokePath(line(fit->before), juce::PathStrokeType(1.3f));
        juce::Path dashed;
        const float dash[] = {4, 3};
        juce::PathStrokeType(1.3f).createDashedStroke(dashed, line(fit->after), dash, 2);
        g.setColour(col::acA);
        g.fillPath(dashed);
    }

    // Pad level moves, sorted by energy share.
    g.setColour(juce::Colour(0xff0a0d14));
    g.fillRoundedRectangle(pads_.toFloat(), 8);
    g.setColour(col::line);
    g.drawRoundedRectangle(pads_.toFloat().reduced(.5f), 8, 1);
    if (!fit) return;
    std::vector<int> rows;
    for (int i = 0; i < KitMixLearner::kPads; ++i)
        if (fit->heard[(size_t)i]) rows.push_back(i);
    std::stable_sort(rows.begin(), rows.end(), [fit](int a, int b) { return fit->share[(size_t)a] > fit->share[(size_t)b]; });
    auto list = pads_.reduced(8, 5);
    g.setFont(monoFont(8));
    for (int i : rows) {
        if (list.getHeight() < 14) break;
        auto row = list.removeFromTop(16);
        const double move = fit->moves[(size_t)i];
        g.setColour(col::textDim);
        g.drawText(juce::String(i + 1).paddedLeft('0', 2) + " " + model_.padName(i), row.withTrimmedRight(50),
                   juce::Justification::centredLeft);
        g.setColour(am::truthy(move) ? col::acA : col::textDim);
        g.drawText(am::truthy(move) ? (move > 0 ? "+" : "") + toFixed(move, 1) : juce::String("HOLD"), row,
                   juce::Justification::centredRight);
        g.setColour(col::textDim.withAlpha(.5f));
        g.fillRect((float)row.getX(), (float)row.getBottom() - 1,
                   (float)row.getWidth() * (float)fit->share[(size_t)i], 1.0f);
    }
}

} // namespace fui
