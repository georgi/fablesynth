#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <unordered_map>
#include <vector>
#include "../dsp/Params.h"

// Shared palette + drawing helpers — a 1:1 transcription of the web app's CSS
// custom properties (src/index.css :root) and the machined-dark panel styling.
namespace fui {

// Target cadence for continuous visual animation; model/layout polling is separate.
inline constexpr int kAnimationHz = 60;

// Unlike isShowing(), this also permits visible offscreen snapshot trees.
inline bool isVisibleInHierarchy(const juce::Component& component) {
    for (auto* c = &component; c != nullptr; c = c->getParentComponent())
        if (!c->isVisible()) return false;
    return true;
}

namespace col {
    const juce::Colour bg          {0xff0a0a0b}; // flat near-black canvas
    const juce::Colour panelHi     {0xff111113}; // raised / live surface
    const juce::Colour panelLo     {0xff0e0e10}; // flat panel surface
    const juce::Colour hover       {0xff141416}; // subtle hover surface
    const juce::Colour line        {juce::Colours::white.withAlpha(0.08f)}; // hairline divider
    const juce::Colour controlLine {juce::Colours::white.withAlpha(0.12f)}; // control border
    const juce::Colour text        {0xfff2f2f0}; // primary ink
    const juce::Colour textDim     {0xff5c5c62}; // low ink
    const juce::Colour textHint    {0xff8a8a90}; // mid ink
    // Refined equal-lightness desaturated studio track/signal accents.
    const juce::Colour acA         {0xff6fd0e6}; // drums / osc A (ice cyan)
    const juce::Colour acB         {0xffe8c27e}; // lead / osc B  (warm sand)
    const juce::Colour acF         {0xffc3a8ee}; // pads / filter (soft lavender)
    const juce::Colour acG         {0xff8edcae}; // bass / BL-1   (soft mint)
    const juce::Colour acN         {0xff9a9aa0}; // neutral monochrome
    const juce::Colour display     {0xff070708}; // scope / plot display box
    const juce::Colour knobBody    {0xff111113};
    const juce::Colour ptr         {0xfff2f2f0};
}

// Maps legacy neon track colours persisted in session JSON into the Minimal
// skin's equal-lightness palette without altering stored session documents.
inline juce::Colour minimalTrackColour(std::uint32_t argb) {
    const std::uint32_t rgb = argb & 0x00ffffffu;
    if (rgb == 0x4de8ffu) return col::acA;
    if (rgb == 0x4dff9eu) return col::acG;
    if (rgb == 0xffa14du) return col::acB;
    if (rgb == 0xb18cffu) return col::acF;
    return juce::Colour(argb);
}

enum class Accent { A, B, F, N };

// Overridable primary accent — the web keys everything off --ac-a so one CSS
// override re-themes a whole machine (BL-1 sets soft mint #8edcae).
inline juce::Colour& accentA() { static juce::Colour c = col::acA; return c; }

// Navigation accent: monochrome ink in the Minimal skin (overridable if needed).
inline juce::Colour& navAccentOverride() { static juce::Colour c; return c; }
inline juce::Colour navAccent() { const auto& o = navAccentOverride(); return o.isTransparent() ? col::text : o; }
// Marks a TextButton as navigation: Minimal hairline off, inverted ink on.
inline void styleNavButton(juce::TextButton& b, float /*onFill*/ = 0.18f) {
    b.setColour(juce::TextButton::buttonColourId, col::bg);
    b.setColour(juce::TextButton::buttonOnColourId, col::text);
    b.setColour(juce::TextButton::textColourOffId, col::textHint);
    b.setColour(juce::TextButton::textColourOnId, col::bg);
    b.getProperties().set("nav", true);
}

inline juce::Colour accentColour(Accent a) {
    switch (a) { case Accent::A: return accentA(); case Accent::B: return col::acB;
                 case Accent::F: return col::acF; case Accent::N: return col::acN; }
    return col::acN;
}

// Tint per MOD_SOURCES index — refined equal-lightness pastels matching the
// Minimal skin. Index 0 (no-source) is transparent.
inline juce::Colour modSourceColour(int srcIndex) {
    switch (srcIndex) {
        case 1:  return col::acA;
        case 2:  return col::acB;
        case 3:  return col::acF;
        case 4:  return col::acN;
        case 5:  return col::acN;
        case 6:  return col::acG;                   // LFO 3
        case 7:  return juce::Colour(0xffe69ab8);   // LFO 4
        case 8:  return juce::Colour(0xffd2b6f4);   // MOD ENV 2
        case 9: case 10: case 11: case 12:
                 return juce::Colour(0xffe6d28a);   // MACRO 1-4
        case 13: case 14: case 15:
                 return col::acN;                   // MOD WHL, AFTERTCH, RANDOM
        default: return juce::Colours::transparentBlack;
    }
}

// Panel: flat minimal surface + 1px hairline border, zero drop shadow.
inline void drawPanel(juce::Graphics& g, juce::Rectangle<float> r, float radius = 10.0f) {
    g.setColour(col::panelLo);
    g.fillRoundedRectangle(r, radius);
    g.setColour(col::line);
    g.drawRoundedRectangle(r.reduced(0.5f), radius, 1.0f);
}

// Inset display box (scope, wavetable, env/filter/lfo views): flat neutral black + hairline.
inline void drawDisplayBox(juce::Graphics& g, juce::Rectangle<float> r, float radius = 7.0f) {
    g.setColour(col::display);
    g.fillRoundedRectangle(r, radius);
    g.setColour(col::line);
    g.drawRoundedRectangle(r.reduced(0.5f), radius, 1.0f);
}

// Text with manual letter-spacing (the web uses CSS letter-spacing on the
// Michroma display font; JUCE has no native tracking, so we advance per glyph).
// Shaping each glyph separately is expensive and labels repaint at 30 Hz, so
// the laid-out arrangement is cached per label (relative to the area origin;
// the area is integral, so the per-glyph rounding matches a direct layout).
inline void drawSpaced(juce::Graphics& g, const juce::String& s, juce::Rectangle<int> area,
                       float tracking, juce::Justification just = juce::Justification::centredLeft) {
    if (s.isEmpty()) return;
    const auto f = g.getCurrentFont();
    const juce::String key = f.toString() + "|" + juce::String(f.getHorizontalScale()) + "|"
        + juce::String(f.getExtraKerningFactor()) + "|" + juce::String(tracking) + "|"
        + juce::String(area.getWidth()) + "x" + juce::String(area.getHeight()) + "|"
        + juce::String(just.getFlags()) + "|" + s;
    struct Entry { juce::GlyphArrangement glyphs; juce::Rectangle<float> bounds; };
    static std::unordered_map<juce::String, Entry> cache;
    auto it = cache.find(key);
    if (it == cache.end()) {
        if (cache.size() > 2048) cache.clear(); // bound memory; labels are a small fixed set
        Entry e;
        float total = 0;
        for (int i = 0; i < s.length(); ++i)
            total += juce::GlyphArrangement::getStringWidth(f, s.substring(i, i + 1)) + tracking;
        total -= tracking;
        float x = 0;
        const float areaWidth = (float)area.getWidth();
        if (just.testFlags(juce::Justification::horizontallyCentred)) x += (areaWidth - total) * 0.5f;
        else if (just.testFlags(juce::Justification::right))          x += areaWidth - total;
        for (int i = 0; i < s.length(); ++i) {
            auto ch = s.substring(i, i + 1);
            // Same layout as Graphics::drawText(ch, rect, centredLeft, false).
            const auto r = juce::Rectangle<float>(x, 0.0f, 40.0f, (float)area.getHeight()).toNearestInt().toFloat();
            juce::GlyphArrangement one;
            one.addCurtailedLineOfText(f, ch, 0.0f, 0.0f, r.getWidth(), false);
            one.justifyGlyphs(0, one.getNumGlyphs(), r.getX(), r.getY(), r.getWidth(), r.getHeight(),
                              juce::Justification::centredLeft);
            e.glyphs.addGlyphArrangement(one);
            x += juce::GlyphArrangement::getStringWidth(f, ch) + tracking;
        }
        e.bounds = e.glyphs.getBoundingBox(0, -1, true);
        it = cache.emplace(key, std::move(e)).first;
    }
    const auto at = juce::AffineTransform::translation((float)area.getX(), (float)area.getY());
    if (!g.clipRegionIntersects(it->second.bounds.transformedBy(at).getSmallestIntegerContainer().expanded(1))) return;
    it->second.glyphs.draw(g, at);
}

// Embedded typefaces (FableFonts binary data): Geist display + Geist Mono
// (Minimal skin). Guarded by __has_include so targets without FableFonts fall back.
#if __has_include("FableFonts.h")
} // namespace fui  (BinaryData header must live outside our namespace)
#include "FableFonts.h"
namespace fui {
namespace detail {
inline juce::Typeface::Ptr embedded(const void* data, int size) {
    return juce::Typeface::createSystemTypefaceFor(data, (size_t) size);
}
inline juce::Typeface::Ptr geistLight()     { static auto t = embedded(fablefonts::GeistLight_ttf,       fablefonts::GeistLight_ttfSize);       return t; }
inline juce::Typeface::Ptr geistRegular()   { static auto t = embedded(fablefonts::GeistRegular_ttf,     fablefonts::GeistRegular_ttfSize);     return t; }
inline juce::Typeface::Ptr geistMonoLight() { static auto t = embedded(fablefonts::GeistMonoLight_ttf,   fablefonts::GeistMonoLight_ttfSize);   return t; }
inline juce::Typeface::Ptr geistMonoReg()   { static auto t = embedded(fablefonts::GeistMonoRegular_ttf, fablefonts::GeistMonoRegular_ttfSize); return t; }
inline juce::Typeface::Ptr geistMonoMed()   { static auto t = embedded(fablefonts::GeistMonoMedium_ttf,  fablefonts::GeistMonoMedium_ttfSize);  return t; }
} // namespace detail
#else
namespace detail {
inline juce::Typeface::Ptr geistLight()     { return nullptr; }
inline juce::Typeface::Ptr geistRegular()   { return nullptr; }
inline juce::Typeface::Ptr geistMonoLight() { return nullptr; }
inline juce::Typeface::Ptr geistMonoReg()   { return nullptr; }
inline juce::Typeface::Ptr geistMonoMed()   { return nullptr; }
} // namespace detail
#endif

inline juce::Font monoFont(float h, bool bold = false) {
    if (auto tf = bold ? detail::geistMonoMed() : detail::geistMonoReg())
        return juce::Font(juce::FontOptions(tf).withPointHeight(h));
    return juce::Font(juce::FontOptions(juce::Font::getDefaultMonospacedFontName(), h,
                                        bold ? juce::Font::bold : juce::Font::plain));
}
inline juce::Font monoFontMedium(float h) {
    if (auto tf = detail::geistMonoMed())
        return juce::Font(juce::FontOptions(tf).withPointHeight(h));
    return monoFont(h);
}
// Sequencer, arp and chord views: dense grids of small labels, set about
// 2 pt above the rack captions so step numbers and chord names stay legible.
inline float seqText(float h) { return h < 12.0f ? h + 2.0f : h + 1.0f; }
inline juce::Font seqFont(float h, bool bold = false) { return monoFont(seqText(h), bold); }
inline juce::Font dispFont(float h) {
    if (auto tf = h >= 13.0f ? detail::geistLight() : detail::geistRegular())
        return juce::Font(juce::FontOptions(tf).withPointHeight(h));
    return juce::Font(juce::FontOptions(h, juce::Font::plain));
}

// ---- Vector icons (visual-parity spec §2) -----------------------------------
// The web uses raw glyphs (▶ ■ ✎ …); no embedded font reliably covers them,
// so the icons are Paths — resolution-independent and identical headless.
// Caller sets the colour; fill every path except iconChevron (stroke 1.6f).

inline juce::Path iconPlay(juce::Rectangle<float> r) {
    juce::Path p;
    p.addTriangle(r.getX(), r.getY(), r.getX(), r.getBottom(), r.getRight(), r.getCentreY());
    return p;
}

inline juce::Path iconStop(juce::Rectangle<float> r) {
    juce::Path p;
    p.addRectangle(r.reduced(r.getWidth() * 0.08f));
    return p;
}

inline juce::Path iconChevron(juce::Rectangle<float> r, bool pointsRight) {
    juce::Path p;
    const float xBack = pointsRight ? r.getX() : r.getRight();
    const float xTip  = pointsRight ? r.getRight() : r.getX();
    p.startNewSubPath(xBack, r.getY());
    p.lineTo(xTip, r.getCentreY());
    p.lineTo(xBack, r.getBottom());
    return p; // stroke with PathStrokeType(1.6f), do not fill
}

inline juce::Path iconPencil(juce::Rectangle<float> r) {
    juce::Path p;
    const float w = r.getWidth() * 0.30f, h = r.getHeight();
    p.addRectangle(-w * 0.5f, -h * 0.5f, w, h * 0.68f);                       // shaft
    p.addTriangle(-w * 0.5f, h * 0.24f, w * 0.5f, h * 0.24f, 0.0f, h * 0.5f); // tip
    p.applyTransform(juce::AffineTransform::rotation(juce::MathConstants<float>::pi * 0.25f)
                         .translated(r.getCentreX(), r.getCentreY()));
    return p;
}

inline juce::Path iconTrash(juce::Rectangle<float> r) {
    juce::Path p;
    p.addRoundedRectangle(r.withTrimmedTop(r.getHeight() * 0.30f)
                              .reduced(r.getWidth() * 0.14f, 0.0f), 1.0f);     // bin
    p.addRectangle(r.getX(), r.getY() + r.getHeight() * 0.16f,
                   r.getWidth(), r.getHeight() * 0.09f);                       // lid
    p.addRectangle(r.getCentreX() - r.getWidth() * 0.16f, r.getY() + r.getHeight() * 0.02f,
                   r.getWidth() * 0.32f, r.getHeight() * 0.10f);               // handle
    return p;
}

inline juce::Path iconPlus(juce::Rectangle<float> r) {
    juce::Path p;
    const float t = juce::jmax(1.5f, r.getWidth() * 0.18f);
    p.addRectangle(r.getCentreX() - t * 0.5f, r.getY(), t, r.getHeight());
    p.addRectangle(r.getX(), r.getCentreY() - t * 0.5f, r.getWidth(), t);
    return p;
}

} // namespace fui
