#pragma once
#include "Fx.h"
#include <algorithm>

namespace fable {
// Four-band WT-1 EQ for BL-1 and each DR-1 pad. Parameter offsets follow
// paramInfo() filtered by fx.eq.*; all state is private to the instrument/pad.
class ParametricEq {
public:
    void prepare(double sr) noexcept {
        sr_ = sr;
        wet_.setTime(0.005, sr);
        guard_.prepare(sr, PeakGuard::kInternalCeiling);
        typeFadeSamples_ = std::max(1, (int)std::lround(0.003 * sr));
        for (auto& b : bands_)
            for (auto* r : {&b.freq, &b.gain, &b.q}) r->setSteps(std::max(1, (int)(sr * .015 / 32)));
        primed_ = false;
        reset();
    }
    void reset() noexcept {
        for (auto& b : bands_) {
            b.l.reset(); b.r.reset();
            b.oldL.reset(); b.oldR.reset();
            b.xfLeft = 0;
            b.type = b.pendingType;
            b.freq.snapToTarget(); b.gain.snapToTarget(); b.q.snapToTarget();
            b.dirty = true;
        }
        wet_.snap(wet_.target);
        guard_.reset();
        left_ = 0;
    }
    void setParams(const float* p) noexcept {
        static constexpr int keys[4][5] = {{5,1,9,10,11}, {3,2,12,13,14},
                                          {6,8,15,16,17}, {7,4,18,19,20}};
        wet_.target = p[0] > .5f ? 1.f : 0.f;
        if (!primed_) wet_.snap(wet_.target);
        for (int i = 0; i < 4; ++i) {
            auto& b = bands_[i]; const auto& k = keys[i];
            const float f = std::log2(std::clamp(p[k[0]], 20.f, 20000.f));
            const float g = p[k[4]] > .5f ? std::clamp(p[k[1]], -15.f, 15.f) : 0.f;
            const float q = std::clamp(p[k[2]], .2f, 12.f);
            const int type = std::clamp((int)p[k[3]], 0, 2);
            if (!primed_) {
                b.freq.snap(f); b.gain.snap(g); b.q.snap(q);
                b.type = b.pendingType = type;
                b.xfLeft = 0;
                b.dirty = true;
            } else {
                b.freq.setTarget(f); b.gain.setTarget(g); b.q.setTarget(q);
                if (b.pendingType != type) { b.pendingType = type; b.dirty = true; }
            }
        }
        primed_ = true;
    }
    void process(float* L, float* R, int n) noexcept {
        static constexpr double kHalfPi = 1.5707963267948966;
        for (int i = 0; i < n; ++i) {
            if (left_-- <= 0) {
                left_ = 31;
                for (auto& b : bands_) {
                    bool changed = b.freq.next(); changed |= b.gain.next(); changed |= b.q.next();
                    if (!(changed || b.dirty)) continue;
                    const double f = std::exp2(b.freq.cur), q = b.q.cur, g = b.gain.cur;
                    if (b.type != b.pendingType) {
                        b.oldL = b.l; b.oldR = b.r;
                        b.type = b.pendingType;
                        b.xfLeft = typeFadeSamples_;
                    }
                    for (auto* filter : {&b.l, &b.r}) {
                        if (b.type == 0) filter->lowShelf(f, g, sr_, q);
                        else if (b.type == 2) filter->highShelf(f, g, sr_, q);
                        else filter->peaking(f, q, g, sr_);
                    }
                    b.dirty = false;
                }
            }
            const float wet = wet_.next();
            if (wet_.target == 0 && wet < 1.e-6f) {
                if (wet != 0) {
                    wet_.snap(0);
                    for (auto& b : bands_) { b.l.reset(); b.r.reset(); b.oldL.reset(); b.oldR.reset(); b.xfLeft = 0; }
                }
                continue; // exact, zero-latency bypass
            }
            double l = L[i], r = R[i];
            for (auto& b : bands_) {
                const double inL = l, inR = r;
                const double newL = b.l.process(inL), newR = b.r.process(inR);
                if (b.xfLeft > 0) {
                    const double oldL = b.oldL.process(inL), oldR = b.oldR.process(inR);
                    const double t = 1.0 - (double)b.xfLeft / (double)typeFadeSamples_;
                    const double gNew = std::sin(t * kHalfPi), gOld = std::cos(t * kHalfPi);
                    l = gOld * oldL + gNew * newL;
                    r = gOld * oldR + gNew * newR;
                    --b.xfLeft;
                } else {
                    l = newL; r = newR;
                }
            }
            L[i] += wet * ((float)l - L[i]); R[i] += wet * ((float)r - R[i]);
            guard_.process(L + i, R + i, 1);
        }
    }
private:
    struct Band {
        Biquad l, r, oldL, oldR;
        ChunkRamp freq, gain, q;
        int type = 1, pendingType = 1, xfLeft = 0;
        bool dirty = true;
    };
    std::array<Band, 4> bands_;
    Smooth wet_;
    PeakGuard guard_;
    double sr_ = 48000;
    int left_ = 0, typeFadeSamples_ = 144;
    bool primed_ = false;
};
} // namespace fable
