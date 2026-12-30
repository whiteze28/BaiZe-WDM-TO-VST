//------------------------------------------------------------------------------
// BzTheme.h - Industrial Console theme palette & LookAndFeel for BaiZeControl
//
// Matches WdmDeviceEditor.h (Scheme 3: cool brushed metal chassis, ink black,
// international orange accents, inverted dark OLED readout panel).
// Pure ASCII source with UTF-8 escapes via BzUi::C().
//------------------------------------------------------------------------------
#pragma once

#include <JuceHeader.h>

namespace BzUi
{
inline const juce::Colour colBg        (0xFFE2E5EB);
inline const juce::Colour colChassisHi (0xFFECEEF2);
inline const juce::Colour colChassisLo (0xFFE4E7EC);
inline const juce::Colour colChassisBd (0xFFC8CDD6);
inline const juce::Colour colModBg     (0xFFF5F6F8);
inline const juce::Colour colModBd     (0xFFCFD4DD);
inline const juce::Colour colKeyBg     (0xFFFFFFFF);
inline const juce::Colour colKeyBd     (0xFFC8CDD6);
inline const juce::Colour colInk       (0xFF16181D);
inline const juce::Colour colInkLip    (0xFF0A0B0E);
inline const juce::Colour colTxOrange  (0xFFFF4F1F);
inline const juce::Colour colTxDark    (0xFFB8320D);
inline const juce::Colour colTitle     (0xFF121418);
inline const juce::Colour colBody      (0xFF5A616E);
inline const juce::Colour colDim       (0xFF7B8392);
inline const juce::Colour colHair      (0xFFD1D5DE);
inline const juce::Colour colOledBg    (0xFF16191F);
inline const juce::Colour colOledBorder(0xFF0C0E12);
inline const juce::Colour colOledDim   (0xFF9AA7BD);
inline const juce::Colour colOledFg    (0xFFEFF3F9);
inline const juce::Colour colOledGreen (0xFF52E5A8);
inline const juce::Colour colOledAmber (0xFFFFC845);
inline const juce::Colour colOledWarm  (0xFFFF9B71);
inline const juce::Colour colOledRed   (0xFFFF6B6B);

inline juce::String C(const char* utf8)
{
    return juce::String::fromUTF8(utf8);
}

constexpr float kTextScale = 1.18f;

inline juce::Font uiFont(float cssSize, bool bold = false)
{
    return juce::Font(juce::FontOptions("Microsoft YaHei",
                                        cssSize * kTextScale,
                                        bold ? juce::Font::bold
                                             : juce::Font::plain));
}

inline juce::Font monoFont(float cssSize, bool bold = false)
{
    return juce::Font(juce::FontOptions("Consolas",
                                        cssSize * kTextScale,
                                        bold ? juce::Font::bold
                                             : juce::Font::plain));
}
} // namespace BzUi

class BzLookAndFeel : public juce::LookAndFeel_V4
{
public:
    BzLookAndFeel()
    {
        setColour(juce::TextButton::buttonColourId, BzUi::colModBg);
        setColour(juce::TextButton::textColourOffId, BzUi::colTitle);
        setColour(juce::TextButton::textColourOnId, juce::Colours::white);
        setColour(juce::TextEditor::backgroundColourId, BzUi::colKeyBg);
        setColour(juce::TextEditor::textColourId, BzUi::colTitle);
        setColour(juce::TextEditor::outlineColourId, BzUi::colModBd);
        setColour(juce::TextEditor::focusedOutlineColourId, BzUi::colTxOrange);
        setColour(juce::TextEditor::highlightColourId, BzUi::colTxOrange.withAlpha(0.22f));
        setColour(juce::ScrollBar::thumbColourId, BzUi::colModBd);
    }

    juce::Font getTextButtonFont(juce::TextButton&, int) override
    {
        return BzUi::uiFont(12.0f, true);
    }

    void drawButtonBackground(juce::Graphics& g, juce::Button& b,
                              const juce::Colour& bgColour, bool isOver, bool isDown) override
    {
        const auto r = b.getLocalBounds().toFloat().reduced(0.5f);
        const bool primary = (bgColour == BzUi::colTxOrange || bgColour == BzUi::colInk);

        if (!b.isEnabled())
        {
            g.setColour(BzUi::colModBg.withAlpha(0.6f));
            g.fillRoundedRectangle(r, 4.0f);
            g.setColour(BzUi::colHair);
            g.drawRoundedRectangle(r, 4.0f, 1.0f);
            return;
        }

        if (primary)
        {
            juce::Colour fill = bgColour;
            if (isDown)      fill = bgColour.darker(0.18f);
            else if (isOver) fill = bgColour.brighter(0.08f);
            const juce::Colour lip = (bgColour == BzUi::colTxOrange) ? BzUi::colTxDark : BzUi::colInkLip;
            g.setColour(lip);
            g.fillRoundedRectangle(r.translated(0.0f, 1.0f), 4.0f);
            g.setColour(fill);
            g.fillRoundedRectangle(r, 4.0f);
            return;
        }

        juce::Colour fill = BzUi::colKeyBg;
        if (isDown)      fill = juce::Colour(0xFFD6DBE4);
        else if (isOver) fill = juce::Colour(0xFFEDF0F5);
        g.setColour(fill);
        g.fillRoundedRectangle(r, 4.0f);
        g.setColour((isOver || isDown) ? BzUi::colInk : BzUi::colModBd);
        g.drawRoundedRectangle(r, 4.0f, 1.0f);
    }

    void fillTextEditorBackground(juce::Graphics& g, int w, int h, juce::TextEditor& ed) override
    {
        const auto b = juce::Rectangle<int>(0, 0, w, h).toFloat().reduced(0.5f);
        g.setColour(ed.findColour(juce::TextEditor::backgroundColourId));
        g.fillRoundedRectangle(b, 4.0f);
    }

    void drawTextEditorOutline(juce::Graphics& g, int w, int h, juce::TextEditor& ed) override
    {
        const auto b = juce::Rectangle<int>(0, 0, w, h).toFloat().reduced(0.5f);
        const bool focused = ed.hasKeyboardFocus(true);
        g.setColour(ed.findColour(focused ? juce::TextEditor::focusedOutlineColourId
                                        : juce::TextEditor::outlineColourId));
        g.drawRoundedRectangle(b, 4.0f, focused ? 1.4f : 1.0f);
    }
};
