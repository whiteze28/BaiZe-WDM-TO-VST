//------------------------------------------------------------------------------
// WdmDeviceEditor.h - shared editor for the WDM bridge plugins
//
// "Industrial Console" theme (Scheme 3): light brushed-chassis card with
// crisp mechanical keycaps (CH 1..4), an inverted dark OLED readout module
// (buffer latency, format, link state), tactile mode rockers, and a 14-segment
// horizontal pixel peak meter.
//
// Everything is painted with plain JUCE primitives (pure ASCII source with UTF-8
// byte escapes for Chinese UI strings via WdmUi::C()).
//
// Two classes:
//   - WdmDeviceUi   : the whole UI as a plain Component (base size 496x248).
//                     Owns a 30 Hz Timer (meter + OLED + footer).
//   - WdmDeviceEditor: thin AudioProcessorEditor that scales the Ui with an
//                     AffineTransform (100 / 150 / 200 %).
//------------------------------------------------------------------------------
#pragma once

#include <JuceHeader.h>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cwchar>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "wdm_audio.h"

namespace WdmUi
{
//------------------------------------------------------------------------------
// Industrial Console palette: cool metal chassis, crisp ink black, international
// orange TX accent, dark OLED panel.
//------------------------------------------------------------------------------
inline const juce::Colour colBg        (0xFFE2E5EB);  // outer background / host backdrop
inline const juce::Colour colChassisHi (0xFFECEEF2);  // chassis top
inline const juce::Colour colChassisLo (0xFFE4E7EC);  // chassis bottom
inline const juce::Colour colChassisBd (0xFFC8CDD6);  // chassis outline
inline const juce::Colour colModBg     (0xFFF5F6F8);  // module panel fill
inline const juce::Colour colModBd     (0xFFCFD4DD);  // module panel border
inline const juce::Colour colKeyBg     (0xFFFFFFFF);  // keycap face
inline const juce::Colour colKeyBd     (0xFFC8CDD6);  // keycap border / shadow lip
inline const juce::Colour colInk       (0xFF16181D);  // primary ink black (RX accent)
inline const juce::Colour colTxOrange  (0xFFFF4F1F);  // international orange (TX accent)
inline const juce::Colour colTxDark    (0xFFB8320D);  // orange keycap lip
inline const juce::Colour colTitle     (0xFF121418);  // main heading ink
inline const juce::Colour colBody      (0xFF5A616E);  // secondary text
inline const juce::Colour colDim       (0xFF7B8392);  // muted micro labels
inline const juce::Colour colHair      (0xFFD1D5DE);  // rule dividers
inline const juce::Colour colOledBg    (0xFF16191F);  // OLED display surface
inline const juce::Colour colOledDim   (0xFF7F8CA3);  // OLED muted caption
inline const juce::Colour colOledFg    (0xFFEFF3F9);  // OLED primary readout
inline const juce::Colour colOledGreen (0xFF52E5A8);  // OLED connected (RX)
inline const juce::Colour colOledAmber (0xFFFFC845);  // OLED connecting
inline const juce::Colour colOledWarm  (0xFFFF9B71);  // OLED standby / TX
inline const juce::Colour colOledRed   (0xFFFF6B6B);  // OLED offline
inline const juce::Colour colPixOff    (0xFFDCE0E7);  // unlit meter cell
inline const juce::Colour colPixOn     (0xFF181B22);  // normal lit meter cell
inline const juce::Colour colPixHot    (0xFFFF4F1F);  // hot / peak lit meter cell

//------------------------------------------------------------------------------
// Structured connection info for the status UI.
//------------------------------------------------------------------------------
struct ConnectionInfo
{
    bool         connected = false;
    bool         ready     = true;  // false = transport up, handshake still running
    juce::String modeName;          // "WASAPI\xe5\x9b\x9e\xe7\x8e\xaf" / "IPC"
    int          sampleRate = 0;    // rate of the ENDPOINT (virtual cable)
    int          channels   = 0;
    int          latencyMs  = 0;
    int          bitsPerSample = 0; // 16 / 24 / 32
    bool         floatFormat   = false;
    bool         resampling    = false;
    int          hostSampleRate = 0;
    std::string  reason;
};

//------------------------------------------------------------------------------
// Interface the two processors implement so the editor can drive them.
//------------------------------------------------------------------------------
struct DeviceSelector
{
    virtual ~DeviceSelector() = default;

    virtual bool         isCaptureDirection() const = 0;  // true = VST-TO-WDM
    virtual juce::String getCurrentDevice() const = 0;
    virtual bool         setDevice(const juce::String& name) = 0;
    virtual juce::String getConnectionStatus() const = 0;

    virtual WdmMode      getMode() const = 0;
    virtual bool         setMode(WdmMode mode) = 0;

    virtual float        getMeterLevel(int channel) const = 0;
    virtual ConnectionInfo getConnectionInfo() const = 0;

    virtual int          getScalePercent() const = 0;
    virtual void         setScalePercent(int pct) = 0;
};

//------------------------------------------------------------------------------
// Parse cable index (1..4) from a BaiZe endpoint friendly name, or 0 if not
// one of the 4 virtual cables.
//------------------------------------------------------------------------------
inline int parseCableChannel(const juce::String& name, bool capture)
{
    const juce::String prefix = capture ? "BaiZe Mic " : "BaiZe Play ";
    const int pos = name.indexOfIgnoreCase(prefix);
    if (pos >= 0)
    {
        const int digitIdx = pos + prefix.length();
        if (digitIdx < name.length())
        {
            const juce::juce_wchar ch = name[digitIdx];
            if (ch >= '1' && ch <= '4')
                return (int)(ch - '0');
        }
    }
    return 0;
}

//------------------------------------------------------------------------------
// Pick a sensible default endpoint when nothing has been saved yet.
//------------------------------------------------------------------------------
inline std::wstring pickDefaultDeviceName(bool capture)
{
    const auto items = enumerateWdmEndpointItems(capture);
    if (items.empty())
        return std::wstring();

    for (const auto& it : items)
        if (it.cable == 1)
            return it.name;
    for (const auto& it : items)
        if (it.cable >= 1 && it.cable <= 4)
            return it.name;

    auto contains = [](const std::wstring& s, const wchar_t* pat) {
        return std::wcsstr(s.c_str(), pat) != nullptr;
    };

    if (capture)
    {
        for (const auto& it : items)
            if (contains(it.name, L"BaiZe") && (contains(it.name, L"Mic") || contains(it.name, L"\x9ea6\x514b\x98ce")))
                return it.name;
        for (const auto& it : items)
            if (contains(it.name, L"BaiZe"))
                return it.name;
        for (const wchar_t* p : { L"\x9ea6\x514b\x98ce", L"WDM", L"Mic", L"Cable" })
            for (const auto& it : items)
                if (contains(it.name, p)) return it.name;
    }
    else
    {
        for (const auto& it : items)
            if (contains(it.name, L"BaiZe") && (contains(it.name, L"Play") || contains(it.name, L"\x64ad\x653e")))
                return it.name;
        for (const auto& it : items)
            if (contains(it.name, L"BaiZe"))
                return it.name;
        for (const wchar_t* p : { L"\x64ad\x653e", L"WDM", L"Play", L"Cable" })
            for (const auto& it : items)
                if (contains(it.name, p)) return it.name;
    }
    return items.front().name;
}

inline juce::String C(const char* utf8) { return juce::String::fromUTF8(utf8); }

constexpr float kTextScale = 1.3f;

inline juce::Font uiFont(float cssSize, bool bold = false)
{
    return juce::Font(juce::FontOptions("Microsoft YaHei",
                                        cssSize * kTextScale,
                                        bold ? juce::Font::bold
                                             : juce::Font::plain));
}

} // namespace WdmUi

//------------------------------------------------------------------------------
// Custom look & feel for Industrial Console dropdowns, popup menu, and buttons.
// Drawable combo text is ALWAYS rendered by JUCE's internal Label -- never draw
// selected text inside drawComboBox().
//------------------------------------------------------------------------------
class WdmLookAndFeel : public juce::LookAndFeel_V4
{
public:
    explicit WdmLookAndFeel(bool isTx = false)
        : mAccent(isTx ? WdmUi::colTxOrange : WdmUi::colInk)
    {
        setColour(juce::PopupMenu::backgroundColourId, juce::Colours::white);
        setColour(juce::PopupMenu::textColourId, WdmUi::colTitle);
        setColour(juce::ComboBox::textColourId, WdmUi::colTitle);
        setColour(juce::ComboBox::arrowColourId, WdmUi::colBody);
        setColour(juce::ComboBox::outlineColourId, juce::Colours::transparentBlack);
        setColour(juce::ComboBox::backgroundColourId, WdmUi::colKeyBg);
        setColour(juce::TextButton::buttonColourId, WdmUi::colModBg);
    }

    juce::Font getComboBoxFont(juce::ComboBox&) override { return WdmUi::uiFont(10.5f, false); }

    void drawComboBox(juce::Graphics& g, int width, int height, bool,
                      int, int, int, int, juce::ComboBox& box) override
    {
        const auto b = juce::Rectangle<int>(0, 0, width, height).toFloat().reduced(0.5f);
        const bool active = box.isMouseOver() || box.isPopupActive()
                            || box.hasKeyboardFocus(true);
        g.setColour(WdmUi::colKeyBg);
        g.fillRoundedRectangle(b, 4.0f);
        g.setColour(active ? mAccent : WdmUi::colModBd);
        g.drawRoundedRectangle(b, 4.0f, 1.0f);

        const auto cx = b.getRight() - 9.5f;
        const auto cy = b.getCentreY();
        juce::Path p;
        p.startNewSubPath(cx - 3.0f, cy - 1.5f);
        p.lineTo(cx, cy + 1.5f);
        p.lineTo(cx + 3.0f, cy - 1.5f);
        g.setColour(active ? mAccent : WdmUi::colBody);
        g.strokePath(p, juce::PathStrokeType(1.4f, juce::PathStrokeType::curved,
                                             juce::PathStrokeType::rounded));
    }

    int getPopupMenuBorderSize() override { return 4; }

    void drawPopupMenuBackground(juce::Graphics& g, int width, int height) override
    {
        const auto b = juce::Rectangle<int>(0, 0, width, height).toFloat();
        g.setColour(juce::Colours::white);
        g.fillRoundedRectangle(b, 5.0f);
        g.setColour(WdmUi::colModBd);
        g.drawRoundedRectangle(b.reduced(0.5f), 5.0f, 1.0f);
    }

    void drawPopupMenuItemWithOptions(juce::Graphics& g,
                                      const juce::Rectangle<int>& area,
                                      bool isHighlighted,
                                      const juce::PopupMenu::Item& item,
                                      const juce::PopupMenu::Options&) override
    {
        if (item.isSeparator)
        {
            auto r = area.reduced(10, 2);
            g.setColour(WdmUi::colHair);
            g.drawHorizontalLine(r.getCentreY(), (float)r.getX(), (float)r.getRight());
            return;
        }
        if (item.isSectionHeader)
        {
            g.setColour(WdmUi::colDim);
            g.setFont(WdmUi::uiFont(10.0f, true));
            g.drawText(item.text, area.reduced(10, 0),
                       juce::Justification::centredLeft, false);
            return;
        }
        if (isHighlighted)
        {
            g.setColour(juce::Colour(0xFFEDF0F5));
            g.fillRoundedRectangle(area.reduced(3, 1).toFloat(), 4.0f);
        }
        const bool customColour = item.colour.getAlpha() > 0;
        g.setColour(customColour ? item.colour : WdmUi::colTitle);
        g.setFont(WdmUi::uiFont(11.0f));
        g.drawText(item.text, area.reduced(10, 0),
                   juce::Justification::centredLeft, false);
    }

    juce::PopupMenu::Options getOptionsForComboBoxPopupMenu(juce::ComboBox& box,
                                                            juce::Label&) override
    {
        const juce::Font f = WdmUi::uiFont(11.0f);
        int w = box.getWidth();
        for (int i = 0; i < box.getNumItems(); ++i)
            w = juce::jmax(w, (int)f.getStringWidth(box.getItemText(i)) + 40);
        return juce::PopupMenu::Options()
            .withMinimumWidth(juce::jmax(box.getWidth(), w))
            .withStandardItemHeight(26);
    }

    juce::Font getTextButtonFont(juce::TextButton&, int) override
    {
        return WdmUi::uiFont(10.0f, true);
    }

    void drawButtonBackground(juce::Graphics& g, juce::Button& b,
                              const juce::Colour&, bool isOver, bool isDown) override
    {
        const auto r = b.getLocalBounds().toFloat().reduced(0.5f);
        juce::Colour fill(0xFFE5E8EE);
        if (isDown)      fill = juce::Colour(0xFFD6DBE4);
        else if (isOver) fill = juce::Colour(0xFFECEEF3);
        g.setColour(fill);
        g.fillRoundedRectangle(r, 4.0f);
        g.setColour((isOver || isDown) ? mAccent : WdmUi::colModBd);
        g.drawRoundedRectangle(r, 4.0f, 1.0f);
    }

private:
    juce::Colour mAccent;
};

//------------------------------------------------------------------------------
// Tactile mechanical keycap for CH 1..4 instant routing.
//------------------------------------------------------------------------------
class KeycapButton : public juce::Component
{
public:
    KeycapButton(int ch, juce::Colour activeBg, juce::Colour activeLip)
        : mChannel(ch), mActiveBg(activeBg), mActiveLip(activeLip)
    {
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
    }

    void setActive(bool a)
    {
        if (mActive != a) { mActive = a; repaint(); }
    }
    bool isActive() const { return mActive; }

    std::function<void(int)> onClick;

    void mouseEnter(const juce::MouseEvent&) override { mHover = true; repaint(); }
    void mouseExit(const juce::MouseEvent&)  override { mHover = false; mDown = false; repaint(); }
    void mouseDown(const juce::MouseEvent&)  override { mDown = true; repaint(); }
    void mouseUp(const juce::MouseEvent& e) override
    {
        const bool inside = getLocalBounds().contains(e.getPosition());
        mDown = false;
        repaint();
        if (inside && onClick)
            onClick(mChannel);
    }

    void paint(juce::Graphics& g) override
    {
        auto bounds = getLocalBounds().toFloat();
        const float lip = mDown ? 0.0f : 2.0f;
        const float pressShift = mDown ? 1.5f : 0.0f;

        auto face = bounds.withTrimmedBottom(2.0f);
        face.translate(0.0f, pressShift);

        if (lip > 0.0f)
        {
            auto shadow = bounds.withTrimmedTop(2.0f);
            g.setColour(mActive ? mActiveLip : WdmUi::colKeyBd);
            g.fillRoundedRectangle(shadow, 4.0f);
        }

        juce::Colour bg = mActive
                              ? mActiveBg
                              : (mHover ? juce::Colour(0xFFFDFDFE) : WdmUi::colKeyBg);
        g.setColour(bg);
        g.fillRoundedRectangle(face, 4.0f);

        g.setColour(mActive ? mActiveBg.darker(0.25f) : WdmUi::colKeyBd);
        g.drawRoundedRectangle(face.reduced(0.5f), 4.0f, 1.0f);

        const juce::Colour ink = mActive ? juce::Colours::white : juce::Colour(0xFF454B56);
        auto innerFace = face.reduced(0.0f, 5.0f);
        auto topArea = innerFace.removeFromTop(innerFace.getHeight() * 0.58f);
        auto botArea = innerFace;

        g.setColour(ink);
        g.setFont(WdmUi::uiFont(12.5f, true));
        g.drawText(juce::String(mChannel), topArea.toNearestInt(),
                   juce::Justification::centred, false);

        g.setColour(ink.withAlpha(0.70f));
        g.setFont(WdmUi::uiFont(7.5f, false));
        g.drawText("CH", botArea.toNearestInt(),
                   juce::Justification::centred, false);
    }

private:
    int mChannel = 1;
    juce::Colour mActiveBg, mActiveLip;
    bool mActive = false;
    bool mHover  = false;
    bool mDown   = false;
};

//------------------------------------------------------------------------------
// Tactile mode rocker button ("IPC" / "WASAPI" / "LOCKED").
//------------------------------------------------------------------------------
class ModeRockerButton : public juce::Component
{
public:
    explicit ModeRockerButton(const juce::String& label, juce::Colour activeBg)
        : mLabel(label), mActiveBg(activeBg)
    {
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
    }

    void setState(bool active, bool lockedDisabled)
    {
        if (mActive != active || mDisabled != lockedDisabled)
        {
            mActive = active;
            mDisabled = lockedDisabled;
            setMouseCursor(mDisabled ? juce::MouseCursor::NormalCursor
                                     : juce::MouseCursor::PointingHandCursor);
            repaint();
        }
    }

    std::function<void()> onClick;

    void mouseEnter(const juce::MouseEvent&) override { mHover = true; repaint(); }
    void mouseExit(const juce::MouseEvent&)  override { mHover = false; mDown = false; repaint(); }
    void mouseDown(const juce::MouseEvent&)  override { if (!mDisabled) { mDown = true; repaint(); } }
    void mouseUp(const juce::MouseEvent& e) override
    {
        const bool fire = !mDisabled && mDown && getLocalBounds().contains(e.getPosition());
        mDown = false;
        repaint();
        if (fire && onClick)
            onClick();
    }

    void paint(juce::Graphics& g) override
    {
        const auto b = getLocalBounds().toFloat().reduced(0.5f);
        juce::Colour bg(0xFFE4E7ED);
        juce::Colour bd = WdmUi::colModBd;
        juce::Colour fg(0xFF565E6B);

        if (mDisabled)
        {
            bg = juce::Colour(0xFFE9ECF1);
            fg = juce::Colour(0xFFA0A7B3);
        }
        else if (mActive)
        {
            bg = mActiveBg;
            bd = mActiveBg.darker(0.2f);
            fg = juce::Colours::white;
        }
        else if (mDown)
        {
            bg = juce::Colour(0xFFD9DDE6);
        }
        else if (mHover)
        {
            bg = juce::Colour(0xFFECEFF4);
            bd = mActiveBg;
        }

        g.setColour(bg);
        g.fillRoundedRectangle(b, 4.0f);
        g.setColour(bd);
        g.drawRoundedRectangle(b, 4.0f, 1.0f);

        g.setColour(fg);
        g.setFont(WdmUi::uiFont(10.0f, true));
        g.drawText(mLabel, getLocalBounds(), juce::Justification::centred, false);
    }

private:
    juce::String mLabel;
    juce::Colour mActiveBg;
    bool mActive   = false;
    bool mDisabled = false;
    bool mHover    = false;
    bool mDown     = false;
};

//------------------------------------------------------------------------------
// Dark inverted OLED display module: protocol tag, endpoint rate/bits, big
// buffer latency digits, and live status footer inside the screen.
//------------------------------------------------------------------------------
class OledDisplay : public juce::Component
{
public:
    explicit OledDisplay(bool isTx) : mIsTx(isTx) {}

    void update(const WdmUi::ConnectionInfo& info)
    {
        juce::String topL;
        if (mIsTx)
            topL = "IPC WRITE";
        else if (info.connected && !info.modeName.startsWithIgnoreCase("IPC"))
            topL = "WASAPI LOOP";
        else
            topL = "IPC BUFFER";

        juce::String topR = "--";
        if (info.connected && info.ready && info.sampleRate > 0)
        {
            const float khz = info.sampleRate / 1000.0f;
            const bool whole = std::abs(khz - std::round(khz)) < 0.05f;
            juce::String rateStr = whole ? juce::String(juce::roundToInt(khz))
                                         : juce::String(khz, 1);
            juce::String bitStr = info.floatFormat
                                      ? "32F"
                                      : (juce::String(info.bitsPerSample > 0 ? info.bitsPerSample : 24) + "B");
            topR = rateStr + "K/" + bitStr;
        }

        juce::String big = "--";
        if (info.connected && info.ready)
            big = (info.latencyMs >= 0 && info.latencyMs < 10)
                      ? ("0" + juce::String(info.latencyMs))
                      : juce::String(info.latencyMs);

        juce::String botL = "OFFLINE";
        juce::Colour botCol = WdmUi::colOledRed;
        juce::String botR = "---";
        if (info.connected && !info.ready)
        {
            botL = mIsTx ? "STANDBY" : "CONNECTING";
            botCol = mIsTx ? WdmUi::colOledWarm : WdmUi::colOledAmber;
            botR = mIsTx ? "WAIT" : "SYNC";
        }
        else if (info.connected)
        {
            botL = "CONNECTED";
            botCol = mIsTx ? WdmUi::colOledWarm : WdmUi::colOledGreen;
            if (info.resampling)
                botR = "RESAMP";
            else if (!mIsTx && info.modeName.startsWithIgnoreCase("IPC"))
                botR = "AUTO";
            else
                botR = "DIRECT";
        }

        if (topL != mTopL || topR != mTopR || big != mBig
            || botL != mBotL || botR != mBotR || botCol != mBotCol)
        {
            mTopL = topL; mTopR = topR; mBig = big;
            mBotL = botL; mBotR = botR; mBotCol = botCol;
            repaint();
        }
    }

    void paint(juce::Graphics& g) override
    {
        const auto b = getLocalBounds().toFloat();
        g.setColour(WdmUi::colOledBg);
        g.fillRoundedRectangle(b, 5.0f);
        g.setColour(juce::Colour(0x28FFFFFF));
        g.drawRoundedRectangle(b.reduced(0.5f), 5.0f, 1.0f);

        auto inner = getLocalBounds().reduced(10, 7);

        // top row
        auto top = inner.removeFromTop(14);
        g.setColour(WdmUi::colOledDim);
        g.setFont(WdmUi::uiFont(9.5f, false));
        g.drawText(mTopL, top, juce::Justification::centredLeft, false);
        g.drawText(mTopR, top, juce::Justification::centredRight, false);

        // bottom row
        auto bot = inner.removeFromBottom(14);
        const float dotR = 3.0f;
        const float dotX = (float)bot.getX() + dotR;
        const float dotY = (float)bot.getCentreY();
        g.setColour(mBotCol);
        g.fillEllipse(dotX - dotR, dotY - dotR, dotR * 2.0f, dotR * 2.0f);

        g.setFont(WdmUi::uiFont(9.5f, true));
        g.drawText(mBotL, bot.withTrimmedLeft(10), juce::Justification::centredLeft, false);
        g.setFont(WdmUi::uiFont(9.5f, false));
        g.drawText(mBotR, bot, juce::Justification::centredRight, false);

        // big center digits + "ms"
        auto mid = inner;
        g.setFont(WdmUi::uiFont(26.0f, true));
        const int numW = juce::roundToInt(g.getCurrentFont().getStringWidthFloat(mBig));
        g.setColour(WdmUi::colOledFg);
        g.drawText(mBig, mid.getX(), mid.getY() - 1, numW + 4, mid.getHeight(),
                   juce::Justification::centredLeft, false);

        g.setColour(WdmUi::colOledDim);
        g.setFont(WdmUi::uiFont(11.0f, false));
        g.drawText("ms", mid.getX() + numW + 5, mid.getY() + 8, 28, mid.getHeight() - 8,
                   juce::Justification::centredLeft, false);
    }

private:
    bool mIsTx = false;
    juce::String mTopL { "IPC BUFFER" };
    juce::String mTopR { "--" };
    juce::String mBig  { "--" };
    juce::String mBotL { "OFFLINE" };
    juce::String mBotR { "---" };
    juce::Colour mBotCol { WdmUi::colOledRed };
};

//------------------------------------------------------------------------------
// 14-segment horizontal pixel LED meter module (L + R), with peak hold and dBFS
// live numerical readout.
//------------------------------------------------------------------------------
class PixelMeterModule : public juce::Component
{
public:
    static constexpr int kSegments = 14;

    void setLevels(float l, float r)
    {
        const float nl = juce::jlimit(0.0f, 1.2f, l);
        const float nr = juce::jlimit(0.0f, 1.2f, r);

        if (nl >= mPeakL) { mPeakL = nl; mHoldL = 22; }
        else if (mHoldL > 0) --mHoldL;
        else mPeakL *= 0.90f;

        if (nr >= mPeakR) { mPeakR = nr; mHoldR = 22; }
        else if (mHoldR > 0) --mHoldR;
        else mPeakR *= 0.90f;

        if (std::abs(nl - mL) > 0.002f || std::abs(nr - mR) > 0.002f
            || mHoldL > 0 || mHoldR > 0 || mPeakL > 0.003f || mPeakR > 0.003f)
        {
            mL = nl;
            mR = nr;
            repaint();
        }
    }

    void paint(juce::Graphics& g) override
    {
        auto b = getLocalBounds().reduced(8, 8);

        // micro header
        auto top = b.removeFromTop(14);
        g.setColour(WdmUi::colBody);
        g.setFont(WdmUi::uiFont(9.5f, true));
        g.drawText("METER", top, juce::Justification::centredLeft, false);
        g.drawText("PEAK", top, juce::Justification::centredRight, false);

        // bottom peak dB readout
        auto bot = b.removeFromBottom(14);
        const float maxPeak = juce::jmax(mPeakL, mPeakR);
        juce::String dbStr = "-inf";
        if (maxPeak > 0.0005f)
        {
            const float db = 20.0f * std::log10(maxPeak);
            dbStr = juce::String(db, 1) + " dB";
        }
        g.setColour(WdmUi::colTitle);
        g.setFont(WdmUi::uiFont(9.5f, true));
        g.drawText(dbStr, bot, juce::Justification::centredLeft, false);
        g.drawText("0 dB", bot, juce::Justification::centredRight, false);

        // center 2 rows of 14 pixel segments
        const int barH = 14;
        const int rowGap = 8;
        const int totalH = barH * 2 + rowGap;
        auto center = b.withSizeKeepingCentre(b.getWidth(), totalH);

        drawRow(g, "L", center.removeFromTop(barH), mL, mPeakL);
        center.removeFromTop(rowGap);
        drawRow(g, "R", center.removeFromTop(barH), mR, mPeakR);
    }

private:
    static int levelToSegments(float level)
    {
        const float clamped = juce::jlimit(0.0f, 1.0f, level);
        const float curved = std::pow(clamped, 0.7f);
        return juce::jlimit(0, kSegments, juce::roundToInt(curved * (float)kSegments));
    }

    static void drawRow(juce::Graphics& g, const char* tag,
                        juce::Rectangle<int> row, float level, float peak)
    {
        auto lab = row.removeFromLeft(12);
        g.setColour(WdmUi::colBody);
        g.setFont(WdmUi::uiFont(10.0f, true));
        g.drawText(tag, lab, juce::Justification::centredLeft, false);
        row.removeFromLeft(4);

        const float gap = 2.0f;
        const float segW = ((float)row.getWidth() - gap * (float)(kSegments - 1))
                           / (float)kSegments;
        const float rx = (float)row.getX();
        const float ry = (float)row.getY();
        const float rh = (float)row.getHeight();

        const int litCount = levelToSegments(level);
        const int peakIdx  = (peak > 0.01f) ? (levelToSegments(peak) - 1) : -1;

        for (int i = 0; i < kSegments; ++i)
        {
            const float x = rx + (float)i * (segW + gap);
            const bool lit = (i < litCount) || (i == peakIdx);
            juce::Colour c = WdmUi::colPixOff;
            if (lit)
                c = (i >= 9) ? WdmUi::colPixHot : WdmUi::colPixOn;

            g.setColour(c);
            g.fillRoundedRectangle(x, ry, segW, rh, 1.5f);
        }
    }

    float mL = 0.0f, mR = 0.0f;
    float mPeakL = 0.0f, mPeakR = 0.0f;
    int mHoldL = 0, mHoldR = 0;
};

//------------------------------------------------------------------------------
// Full editor UI at base size 496x248 (Industrial Console).
//------------------------------------------------------------------------------
class WdmDeviceUi : public juce::Component, private juce::Timer
{
public:
    static constexpr int kBaseW = 496;
    static constexpr int kBaseH = 248;

    explicit WdmDeviceUi(WdmUi::DeviceSelector& sel)
        : mSel(sel),
          mIsTx(sel.isCaptureDirection()),
          mLook(mIsTx),
          mOled(mIsTx),
          mModeBtnPrimary(mIsTx
                              ? WdmUi::C("\x49\x50\x43\x20\xe7\x9b\xb4\xe5\x86\x99")
                              : WdmUi::C("\x49\x50\x43\x20\xe5\x85\xb1\xe4\xba\xab"),
                          mIsTx ? WdmUi::colTxOrange : WdmUi::colInk),
          mModeBtnSecondary(mIsTx
                                ? WdmUi::C("\xe9\x94\x81\xe5\xae\x9a")
                                : "WASAPI",
                            mIsTx ? WdmUi::colTxOrange : WdmUi::colInk)
    {
        // build 55 (P1-3): never mutate JUCE's process-global default LookAndFeel
        // from a plug-in editor.  Bind our private LookAndFeel to this UI subtree
        // (child controls already explicitly use mLook) and detach it in dtor.
        setLookAndFeel(&mLook);

        // ---- header ---------------------------------------------------------
        mDirTag.setJustificationType(juce::Justification::centred);
        mDirTag.setFont(WdmUi::uiFont(9.5f, true));
        mDirTag.setColour(juce::Label::textColourId, juce::Colours::white);
        mDirTag.setText(mIsTx ? WdmUi::C("TX \xc2\xb7 OUT") : WdmUi::C("RX \xc2\xb7 IN"),
                        juce::dontSendNotification);
        addAndMakeVisible(mDirTag);

        mTitle.setJustificationType(juce::Justification::centredLeft);
        mTitle.setFont(WdmUi::uiFont(14.0f, true));
        mTitle.setColour(juce::Label::textColourId, WdmUi::colTitle);
        mTitle.setText(mIsTx ? "VST-TO-WDM" : "WDM-TO-VST",
                       juce::dontSendNotification);
        addAndMakeVisible(mTitle);

        mSubtitle.setJustificationType(juce::Justification::centredLeft);
        mSubtitle.setFont(WdmUi::uiFont(10.0f, false));
        mSubtitle.setColour(juce::Label::textColourId, WdmUi::colBody);
        mSubtitle.setText(mIsTx
                              ? WdmUi::C("\xe5\xae\xbf\xe4\xb8\xbb\x20\x2d\x3e\x20\xe8\x99\x9a\xe6\x8b\x9f\xe9\xba\xa6")
                              : WdmUi::C("\xe7\xb3\xbb\xe7\xbb\x9f\xe9\x9f\xb3\xe9\xa2\x91\x20\x2d\x3e\x20\xe5\xae\xbf\xe4\xb8\xbb"),
                          juce::dontSendNotification);
        addAndMakeVisible(mSubtitle);

        mRefreshBtn.setButtonText(WdmUi::C("\xe5\x88\xb7\xe6\x96\xb0"));
        mRefreshBtn.setLookAndFeel(&mLook);
        mRefreshBtn.setColour(juce::TextButton::textColourOffId, WdmUi::colTitle);
        mRefreshBtn.setColour(juce::TextButton::textColourOnId, WdmUi::colTitle);
        mRefreshBtn.onClick = [this] { refreshList(); };
        addAndMakeVisible(mRefreshBtn);

        mScaleBox.setTextWhenNoChoicesAvailable(WdmUi::C("\xe2\x80\x94"));
        mScaleBox.setLookAndFeel(&mLook);
        mScaleBox.setColour(juce::ComboBox::textColourId, WdmUi::colTitle);
        mScaleBox.setJustificationType(juce::Justification::centredLeft);
        mScaleBox.addItem("100%", 100);
        mScaleBox.addItem("150%", 150);
        mScaleBox.addItem("200%", 200);
        mScaleBox.onChange = [this]
        {
            if (mSuppressChange) return;
            const int pct = mScaleBox.getSelectedId();
            if (pct <= 0) return;
            mScalePercent = pct;
            mSel.setScalePercent(pct);
            if (onScaleChanged) onScaleChanged(pct);
        };
        addAndMakeVisible(mScaleBox);

        // ---- module 1: keycaps 1..4 + full endpoint combo -------------------
        const juce::Colour keyBg  = mIsTx ? WdmUi::colTxOrange : WdmUi::colInk;
        const juce::Colour keyLip = mIsTx ? WdmUi::colTxDark : juce::Colours::black;
        for (int i = 0; i < 4; ++i)
        {
            mKeys[i] = std::make_unique<KeycapButton>(i + 1, keyBg, keyLip);
            mKeys[i]->onClick = [this](int ch) { selectCableChannel(ch); };
            addAndMakeVisible(*mKeys[i]);
        }

        mDeviceBox.setTextWhenNoChoicesAvailable(
            WdmUi::C("\xe6\x9c\xaa\xe5\x8f\x91\xe7\x8e\xb0\xe5\x8f\xaf\xe7\x94\xa8\xe8\xae\xbe\xe5\xa4\x87"));
        mDeviceBox.setTextWhenNothingSelected(
            WdmUi::C("\xe8\xaf\xb7\xe9\x80\x89\xe6\x8b\xa9\xe8\xae\xbe\xe5\xa4\x87"));
        mDeviceBox.setLookAndFeel(&mLook);
        mDeviceBox.setColour(juce::ComboBox::textColourId, WdmUi::colTitle);
        mDeviceBox.setJustificationType(juce::Justification::centredLeft);
        mDeviceBox.onChange = [this]
        {
            if (mSuppressChange) return;
            const auto name = mDeviceBox.getText();
            if (!name.isEmpty())
            {
                if (!mSel.setDevice(name))
                    restoreSelection();
                else
                {
                    syncKeycapHighlight(name);
                    mLastSyncedName = name;
                }
            }
        };
        addAndMakeVisible(mDeviceBox);

        // ---- module 2: OLED + mechanical mode rockers -----------------------
        addAndMakeVisible(mOled);
        mModeBtnPrimary.onClick = [this]
        {
            if (!mSel.setMode(WdmMode::IpcSharedMemory))
                restoreModeSelection();
            else
                restoreModeSelection();
        };
        mModeBtnSecondary.onClick = [this]
        {
            if (mIsTx) return;
            if (!mSel.setMode(WdmMode::WasapiExclusive))
                restoreModeSelection();
            else
                restoreModeSelection();
        };
        addAndMakeVisible(mModeBtnPrimary);
        addAndMakeVisible(mModeBtnSecondary);

        // ---- module 3: pixel meter ------------------------------------------
        addAndMakeVisible(mMeter);

        // ---- footer labels --------------------------------------------------
        mFootLeft.setJustificationType(juce::Justification::centredLeft);
        mFootLeft.setFont(WdmUi::uiFont(9.5f, false));
        mFootLeft.setColour(juce::Label::textColourId, WdmUi::colBody);
        mFootLeft.setText(mIsTx ? WdmUi::C("BAIZE AUDIO \xc2\xb7 MODULE 02")
                                : WdmUi::C("BAIZE AUDIO \xc2\xb7 MODULE 01"),
                          juce::dontSendNotification);
        addAndMakeVisible(mFootLeft);

        mFootRight.setJustificationType(juce::Justification::centredRight);
        mFootRight.setFont(WdmUi::uiFont(9.5f, false));
        mFootRight.setColour(juce::Label::textColourId, WdmUi::colBody);
        addAndMakeVisible(mFootRight);

        // Restore persisted window scale.
        mSuppressChange = true;
        mScalePercent = mSel.getScalePercent();
        mScaleBox.setSelectedId(mScalePercent, juce::dontSendNotification);
        mSuppressChange = false;

        setSize(kBaseW, kBaseH);
        restoreModeSelection();
        {
            std::lock_guard<std::mutex> lk(mEnumMutex);
            mEnumRequested = true;
        }
        mEnumThread = std::thread([this] { enumWorker(); });
        startTimerHz(30);
    }

    ~WdmDeviceUi() override
    {
        stopTimer();
        {
            std::lock_guard<std::mutex> lk(mEnumMutex);
            mEnumStop = true;
        }
        mEnumCv.notify_all();
        if (mEnumThread.joinable())
            mEnumThread.join();
        setLookAndFeel(nullptr);
    }

    void setScaleFactor(int pct)
    {
        mScalePercent = juce::jlimit(100, 200, pct);
        setTransform(juce::AffineTransform::scale(mScalePercent / 100.0f));
    }

    int getScalePercent() const { return mScalePercent; }

    std::function<void(int)> onScaleChanged;

    void paint(juce::Graphics& g) override
    {
        g.fillAll(WdmUi::colBg);

        const auto card = getLocalBounds().reduced(6).toFloat();
        juce::DropShadow ds(juce::Colour(0x2A000000), 8, juce::Point<int>(0, 2));
        juce::Path shadowPath;
        shadowPath.addRoundedRectangle(card, 10.0f);
        ds.drawForPath(g, shadowPath);

        juce::Path cardPath;
        cardPath.addRoundedRectangle(card, 10.0f);
        g.saveState();
        g.reduceClipRegion(cardPath);
        juce::ColourGradient bg(WdmUi::colChassisHi, card.getX(), card.getY(),
                                WdmUi::colChassisLo, card.getX(), card.getBottom(),
                                false);
        g.setGradientFill(bg);
        g.fillRect(card.expanded(1.0f));
        g.restoreState();

        g.setColour(WdmUi::colChassisBd);
        g.drawRoundedRectangle(card.reduced(0.5f), 10.0f, 1.0f);

        // Top bevel highlight
        g.setColour(juce::Colour(0xB0FFFFFF));
        g.drawHorizontalLine((int)card.getY() + 1, card.getX() + 10.0f, card.getRight() - 10.0f);

        // Header divider rule
        const int headerBottom = (int)card.getY() + 40;
        g.setColour(WdmUi::colHair);
        g.drawHorizontalLine(headerBottom, card.getX() + 12.0f, card.getRight() - 12.0f);

        // RX / TX solid badge background
        if (!mDirTagBounds.isEmpty())
        {
            g.setColour(mIsTx ? WdmUi::colTxOrange : WdmUi::colInk);
            g.fillRoundedRectangle(mDirTagBounds.toFloat(), 3.0f);
        }

        // Three module frames
        for (int i = 0; i < 3; ++i)
        {
            const auto mb = mModBounds[i].toFloat();
            g.setColour(WdmUi::colModBg);
            g.fillRoundedRectangle(mb, 6.0f);
            g.setColour(WdmUi::colModBd);
            g.drawRoundedRectangle(mb.reduced(0.5f), 6.0f, 1.0f);
        }

        // Module 1 micro headers ("CABLE" / "PLAY" or "MIC")
        {
            auto m1Top = mModBounds[0].reduced(8, 7).removeFromTop(14);
            g.setColour(WdmUi::colBody);
            g.setFont(WdmUi::uiFont(9.5f, true));
            g.drawText("CABLE", m1Top, juce::Justification::centredLeft, false);
            g.drawText(mIsTx ? "MIC" : "PLAY", m1Top, juce::Justification::centredRight, false);
        }
    }

    void resized() override
    {
        auto inner = getLocalBounds().reduced(6).reduced(12, 10);

        // ---- header (height 30 + 10 divider gap) --------------------------
        auto header = inner.removeFromTop(26);
        mDirTagBounds = header.removeFromLeft(56).withSizeKeepingCentre(56, 18);
        mDirTag.setBounds(mDirTagBounds);
        header.removeFromLeft(8);

        mScaleBox.setBounds(header.removeFromRight(62).withSizeKeepingCentre(62, 24));
        header.removeFromRight(6);
        mRefreshBtn.setBounds(header.removeFromRight(52).withSizeKeepingCentre(52, 24));
        header.removeFromRight(6);

        mTitle.setBounds(header.removeFromLeft(102));
        mSubtitle.setBounds(header);

        inner.removeFromTop(12);   // space for divider

        // ---- footer ---------------------------------------------------------
        auto footer = inner.removeFromBottom(18);
        const int leftW = 190;
        mFootLeft.setBounds(footer.removeFromLeft(leftW));
        mFootRight.setBounds(footer);

        inner.removeFromBottom(6);

        // ---- 3-column module grid -------------------------------------------
        const int gap = 8;
        mModBounds[0] = inner.removeFromLeft(166);
        inner.removeFromLeft(gap);
        mModBounds[1] = inner.removeFromLeft(162);
        inner.removeFromLeft(gap);
        mModBounds[2] = inner;

        // Module 1 inner: header(20) + keys(46) + combo(26)
        {
            auto m1 = mModBounds[0].reduced(8, 8);
            m1.removeFromTop(19);
            mDeviceBox.setBounds(m1.removeFromBottom(26));
            m1.removeFromBottom(6);

            auto keyRow = m1.withSizeKeepingCentre(m1.getWidth(), 46);
            const int kgap = 4;
            const int kw = (keyRow.getWidth() - kgap * 3) / 4;
            for (int i = 0; i < 4; ++i)
            {
                mKeys[i]->setBounds(keyRow.removeFromLeft(kw));
                if (i < 3) keyRow.removeFromLeft(kgap);
            }
        }

        // Module 2 inner: OLED(90) + mode rockers(28)
        {
            auto m2 = mModBounds[1].reduced(8, 8);
            auto sw = m2.removeFromBottom(28);
            m2.removeFromBottom(6);
            mOled.setBounds(m2);

            const int swGap = 5;
            const int swW = (sw.getWidth() - swGap) / 2;
            mModeBtnPrimary.setBounds(sw.removeFromLeft(swW));
            sw.removeFromLeft(swGap);
            mModeBtnSecondary.setBounds(sw);
        }

        // Module 3 inner: pixel meter takes full module area
        mMeter.setBounds(mModBounds[2]);
    }

    void refreshUi()
    {
        const auto info = mSel.getConnectionInfo();
        mOled.update(info);
        updateModeButtons(info);
        updateFooterSummary(info);

        const auto current = mSel.getCurrentDevice();
        syncKeycapHighlight(current);
        if (!current.isEmpty() && !mLastNames.isEmpty() && !mDeviceBox.isPopupActive()
            && (current != mLastSyncedName || mDeviceBox.getSelectedItemIndex() < 0))
        {
            selectName(current, false);
            mLastSyncedName = current;
        }

        const int selScale = juce::jlimit(100, 200, mSel.getScalePercent());
        if (selScale != mScalePercent && !mScaleBox.isPopupActive())
        {
            mSuppressChange = true;
            mScaleBox.setSelectedId(selScale, juce::dontSendNotification);
            mSuppressChange = false;
            if (onScaleChanged)
                onScaleChanged(selScale);
            else
                setScaleFactor(selScale);
        }

        const float release = 0.82f;
        const float l = juce::jmax(mSel.getMeterLevel(0), mSmoothL * release);
        const float r = juce::jmax(mSel.getMeterLevel(1), mSmoothR * release);
        mSmoothL = l;
        mSmoothR = r;
        mMeter.setLevels(l, r);
    }

private:
    void timerCallback() override
    {
        refreshUi();

        juce::StringArray freshNames;
        std::vector<int> freshCables;
        bool hasFresh = false;
        {
            std::lock_guard<std::mutex> lk(mEnumMutex);
            if (mEnumReady)
            {
                freshNames  = std::move(mEnumResult);
                freshCables = std::move(mEnumCables);
                mEnumReady = false;
                hasFresh = true;
            }
        }
        if (hasFresh && (freshNames != mLastNames || freshCables != mLastCables))
        {
            mLastNames  = freshNames;
            mLastCables = freshCables;
            populateList();
        }
        if (++mTick >= 60)
        {
            mTick = 0;
            std::lock_guard<std::mutex> lk(mEnumMutex);
            mEnumRequested = true;
            mEnumCv.notify_one();
        }
    }

    void enumWorker()
    {
        const bool capture = mIsTx;
        // Hold MTA COM for the lifetime of this worker thread so 2s polls don't
        // repeatedly initialize/uninitialize COM apartments.
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comCounted = (comHr == S_OK || comHr == S_FALSE);
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lk(mEnumMutex);
                mEnumCv.wait(lk, [this] { return mEnumStop || mEnumRequested; });
                if (mEnumStop) break;
                mEnumRequested = false;
            }
            juce::StringArray outNames;
            std::vector<int>  outCables;
            for (const auto& item : enumerateWdmEndpointItems(capture))
            {
                outNames.add(juce::String(item.name.c_str()));
                outCables.push_back(item.cable);
            }
            {
                std::lock_guard<std::mutex> lk(mEnumMutex);
                mEnumResult = std::move(outNames);
                mEnumCables = std::move(outCables);
                mEnumReady = true;
            }
        }
        if (comCounted)
            CoUninitialize();
    }

    void refreshList()
    {
        restoreModeSelection();
        {
            std::lock_guard<std::mutex> lk(mEnumMutex);
            mEnumRequested = true;
        }
        mEnumCv.notify_one();
    }

    void populateList()
    {
        mSuppressChange = true;
        mDeviceBox.clear();
        for (const auto& n : mLastNames)
            mDeviceBox.addItem(n, mDeviceBox.getNumItems() + 1);
        mSuppressChange = false;
        mLastSyncedName.clear();

        const auto current = mSel.getCurrentDevice();
        if (!current.isEmpty())
        {
            selectName(current, false);
        }
        else if (!mLastNames.isEmpty())
        {
            int defIdx = 0;
            for (int i = 0; i < mLastNames.size(); ++i)
            {
                if (cableChannelForIndex(i) == 1) { defIdx = i; break; }
            }
            selectName(mLastNames[defIdx], true);
        }
        else
        {
            syncKeycapHighlight(juce::String());
        }
    }

    int cableChannelForIndex(int idx) const
    {
        if (idx >= 0 && idx < (int)mLastCables.size())
        {
            const int c = mLastCables[(size_t)idx];
            if (c >= 1 && c <= 4)
                return c;
        }
        if (idx >= 0 && idx < mLastNames.size())
            return WdmUi::parseCableChannel(mLastNames[idx], mIsTx);
        return 0;
    }

    int cableChannelForName(const juce::String& name) const
    {
        if (name.isEmpty())
            return 0;
        int idx = mLastNames.indexOf(name);
        if (idx < 0)
            for (int i = 0; i < mLastNames.size(); ++i)
                if (mLastNames[i].equalsIgnoreCase(name)) { idx = i; break; }
        if (idx >= 0)
            return cableChannelForIndex(idx);
        return WdmUi::parseCableChannel(name, mIsTx);
    }

    void selectCableChannel(int ch)
    {
        for (int i = 0; i < mLastNames.size(); ++i)
        {
            if (cableChannelForIndex(i) == ch)
            {
                selectName(mLastNames[i], true);
                return;
            }
        }
        // Fallback if list hasn't populated yet: ask background enumerator to refresh.
        {
            std::lock_guard<std::mutex> lk(mEnumMutex);
            mEnumRequested = true;
        }
        mEnumCv.notify_one();
    }

    void syncKeycapHighlight(const juce::String& name)
    {
        const int activeCh = cableChannelForName(name);
        for (int i = 0; i < 4; ++i)
            if (mKeys[i])
                mKeys[i]->setActive(activeCh == (i + 1));
    }

    void selectName(const juce::String& name, bool apply)
    {
        int idx = mLastNames.indexOf(name);
        if (idx < 0)
            for (int i = 0; i < mLastNames.size(); ++i)
                if (mLastNames[i].equalsIgnoreCase(name)) { idx = i; break; }
        if (idx < 0)
            for (int i = 0; i < mLastNames.size(); ++i)
                if (mLastNames[i].containsIgnoreCase(name) || name.containsIgnoreCase(mLastNames[i])) { idx = i; break; }
        if (idx < 0)
        {
            const int ch = cableChannelForName(name);
            if (ch >= 1 && ch <= 4)
                for (int i = 0; i < mLastNames.size(); ++i)
                    if (cableChannelForIndex(i) == ch) { idx = i; break; }
        }
        if (idx < 0)
            return;

        mSuppressChange = true;
        mDeviceBox.setSelectedItemIndex(idx, juce::dontSendNotification);
        mSuppressChange = false;
        syncKeycapHighlight(mLastNames[idx]);
        mLastSyncedName = apply ? mLastNames[idx] : name;

        if (apply)
        {
            mSuppressChange = true;
            mSel.setDevice(mLastNames[idx]);
            mSuppressChange = false;
        }
    }

    void restoreSelection()
    {
        mSuppressChange = true;
        const auto current = mSel.getCurrentDevice();
        if (!current.isEmpty())
            selectName(current, false);
        else
            mDeviceBox.setSelectedItemIndex(0, juce::dontSendNotification);
        mSuppressChange = false;
    }

    void restoreModeSelection()
    {
        if (mIsTx)
        {
            mModeBtnPrimary.setState(true, false);
            mModeBtnSecondary.setState(false, true);
            return;
        }
        const bool isIpc = (mSel.getMode() == WdmMode::IpcSharedMemory);
        mModeBtnPrimary.setState(isIpc, false);
        mModeBtnSecondary.setState(!isIpc, false);
    }

    void updateModeButtons(const WdmUi::ConnectionInfo& info)
    {
        if (mIsTx)
        {
            mModeBtnPrimary.setState(true, false);
            mModeBtnSecondary.setState(false, true);
            return;
        }
        // Highlight actual effective transport if connected, else requested mode.
        const bool isIpc = info.connected
                               ? info.modeName.startsWithIgnoreCase("IPC")
                               : (mSel.getMode() == WdmMode::IpcSharedMemory);
        mModeBtnPrimary.setState(isIpc, false);
        mModeBtnSecondary.setState(!isIpc, false);
    }

    void updateFooterSummary(const WdmUi::ConnectionInfo& info)
    {
        juce::String text;
        if (info.connected && !info.ready)
        {
            text = mIsTx
                       ? WdmUi::C("\xe7\xad\x89\xe5\xbe\x85\xe8\x99\x9a\xe6\x8b\x9f\xe9\xba\xa6\xe6\xbf\x80\xe6\xb4\xbb\xe2\x80\xa6")
                       : WdmUi::C("\xe6\xad\xa3\xe5\x9c\xa8\xe8\xbf\x9e\xe6\x8e\xa5\xe8\xae\xbe\xe5\xa4\x87\xe2\x80\xa6");
        }
        else if (info.connected)
        {
            text = info.modeName + WdmUi::C("\x20\xc2\xb7\x20");
            if (info.resampling && info.hostSampleRate > 0)
            {
                text += WdmUi::C("\xe9\x87\x8d\xe9\x87\x87\xe6\xa0\xb7") + " ("
                      + juce::String(info.sampleRate)
                      + WdmUi::C("\x20\xe2\x86\x92\x20")
                      + juce::String(info.hostSampleRate) + ")";
            }
            else if (!mIsTx && info.modeName.startsWithIgnoreCase("IPC"))
            {
                text += WdmUi::C("\xe5\x8e\x9f\xe7\x8e\x87\xe7\x9b\xb4\xe9\x80\x9a\x20\xc2\xb7\x20\xe8\x87\xaa\xe9\x80\x82\xe5\xba\x94\xe6\x8a\x97\xe6\x8a\x96\xe5\x8a\xa8");
            }
            else
            {
                text += WdmUi::C("\xe5\x8e\x9f\xe7\x8e\x87\xe7\x9b\xb4\xe9\x80\x9a\x20\xc2\xb7\x20\xe5\xb7\xb2\xe8\xbf\x9e\xe6\x8e\xa5");
            }
        }
        else if (!info.reason.empty())
        {
            text = juce::String::fromUTF8(info.reason.c_str());
        }
        else
        {
            text = WdmUi::C("\xe6\x9c\xaa\xe8\xbf\x9e\xe6\x8e\xa5\xef\xbc\x88\xe8\xaf\xb7\xe5\x9c\xa8\xe5\xb7\xa6\xe4\xbe\xa7\xe9\x80\x89\xe6\x8b\xa9\xef\xbc\x89");
        }

        if (mFootRight.getText() != text)
            mFootRight.setText(text, juce::dontSendNotification);
    }

    WdmUi::DeviceSelector& mSel;
    bool mIsTx = false;
    WdmLookAndFeel mLook;

    juce::Label mDirTag;
    juce::Label mTitle;
    juce::Label mSubtitle;
    juce::TextButton mRefreshBtn;
    juce::ComboBox mScaleBox;

    std::array<std::unique_ptr<KeycapButton>, 4> mKeys;
    juce::ComboBox mDeviceBox;

    OledDisplay mOled;
    ModeRockerButton mModeBtnPrimary;
    ModeRockerButton mModeBtnSecondary;

    PixelMeterModule mMeter;

    juce::Label mFootLeft;
    juce::Label mFootRight;

    juce::Rectangle<int> mDirTagBounds;
    std::array<juce::Rectangle<int>, 3> mModBounds;

    juce::StringArray mLastNames;
    std::vector<int>  mLastCables;
    juce::String      mLastSyncedName;
    float mSmoothL = 0.0f, mSmoothR = 0.0f;
    int mScalePercent = 100;
    int mTick = 0;
    bool mSuppressChange = false;

    std::mutex              mEnumMutex;
    std::condition_variable mEnumCv;
    bool                    mEnumStop = false;
    bool                    mEnumRequested = false;
    bool                    mEnumReady = false;
    juce::StringArray       mEnumResult;
    std::vector<int>        mEnumCables;
    std::thread             mEnumThread;
};

#ifndef WDM_NO_PROCESSOR_EDITOR
class WdmDeviceEditor : public juce::AudioProcessorEditor
{
public:
    WdmDeviceEditor(juce::AudioProcessor& processor, WdmUi::DeviceSelector& sel)
        : juce::AudioProcessorEditor(&processor), mUi(sel)
    {
        mUi.onScaleChanged = [this](int pct) { setScaleFactor(pct); };
        addAndMakeVisible(mUi);
        setScaleFactor(mUi.getScalePercent());
    }

    void resized() override
    {
        mUi.setBounds(0, 0, WdmDeviceUi::kBaseW, WdmDeviceUi::kBaseH);
    }

private:
    void setScaleFactor(int pct)
    {
        mUi.setScaleFactor(pct);
        const float s = pct / 100.0f;
        setSize(juce::roundToInt(WdmDeviceUi::kBaseW * s),
                juce::roundToInt(WdmDeviceUi::kBaseH * s));
    }

    WdmDeviceUi mUi;
};
#endif  // WDM_NO_PROCESSOR_EDITOR
