#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include "Theme.h"

// Dark styling for the few stock widgets used (combo boxes for the mod-matrix +
// preset selector, and the preset-bar text buttons), matching the web CSS.
namespace fui {

class DarkLNF : public juce::LookAndFeel_V4 {
public:
    DarkLNF() {
        setColour(juce::PopupMenu::backgroundColourId, col::panelHi);
        setColour(juce::PopupMenu::textColourId, col::text);
        setColour(juce::PopupMenu::highlightedBackgroundColourId, juce::Colours::white.withAlpha(0.10f));
        setColour(juce::PopupMenu::highlightedTextColourId, col::text);
        setColour(juce::ComboBox::textColourId, col::text);
        // Tooltips (the editors own a juce::TooltipWindow each).
        setColour(juce::TooltipWindow::backgroundColourId, col::panelHi);
        setColour(juce::TooltipWindow::textColourId, col::text);
        setColour(juce::TooltipWindow::outlineColourId, col::controlLine);
    }

    void drawComboBox(juce::Graphics& g, int w, int h, bool, int, int, int, int, juce::ComboBox& box) override {
        auto r = juce::Rectangle<float>(0, 0, (float)w, (float)h);
        g.setColour(col::bg);
        g.fillRoundedRectangle(r, 6.0f);
        g.setColour(box.hasKeyboardFocus(false) ? juce::Colours::white.withAlpha(0.40f) : col::controlLine);
        g.drawRoundedRectangle(r.reduced(0.5f), 6.0f, 1.0f);
        // arrow
        juce::Path p;
        float ax = (float)w - 13, ay = (float)h * 0.5f - 2;
        p.addTriangle(ax, ay, ax + 7, ay, ax + 3.5f, ay + 5);
        g.setColour(col::textDim);
        g.fillPath(p);
    }
    juce::Font getComboBoxFont(juce::ComboBox&) override { return monoFont(10.0f); }
    void positionComboBoxText(juce::ComboBox& box, juce::Label& label) override {
        label.setBounds(9, 0, box.getWidth() - 22, box.getHeight());
        label.setFont(monoFont(10.0f));
    }

    void drawButtonBackground(juce::Graphics& g, juce::Button& b, const juce::Colour&,
                              bool over, bool down) override {
        auto r = b.getLocalBounds().toFloat();
        const bool on = b.getToggleState();
        const bool isNav = b.getProperties().contains("nav");
        const auto offBg = over || down ? col::hover : col::bg;
        g.setColour(on ? b.findColour(juce::TextButton::buttonOnColourId) : offBg);
        g.fillRoundedRectangle(r, 6.0f);
        if (isNav)
            g.setColour(on ? col::text : (over || down ? juce::Colours::white.withAlpha(0.40f) : col::controlLine));
        else
            g.setColour(on ? b.findColour(juce::TextButton::buttonOnColourId)
                           : (over || down ? juce::Colours::white.withAlpha(0.40f) : col::controlLine));
        g.drawRoundedRectangle(r.reduced(0.5f), 6.0f, 1.0f);
    }
    juce::Font getTextButtonFont(juce::TextButton&, int) override { return monoFont(10.5f); }
};

} // namespace fui
