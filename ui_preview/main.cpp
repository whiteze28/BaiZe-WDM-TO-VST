//------------------------------------------------------------------------------
// ui_preview / main.cpp
//
// Off-screen preview of WdmDeviceEditor.h: renders the editor UI to PNGs at
// 100 / 150 / 200 % so the theme, the L/R meter, the scale combo and the
// footer can be inspected without opening a DAW.  Not part of the shipped
// plugins -- build manually and delete the generated PNGs before committing.
//
// The editor UI lives in a (hidden) DocumentWindow; createComponentSnapshot
// renders it reliably, with scaleFactor doing the 100/150/200 % zoom.
//------------------------------------------------------------------------------
#include <JuceHeader.h>
#include <cstdlib>
#include "WdmDeviceEditor.h"

// The editor (and pickDefaultDeviceName) only reach enumerateWdmEndpoints from
// wdm_audio.h; stub it here so we don't have to link wdm_audio.cpp.
std::vector<std::wstring> enumerateWdmEndpoints(bool capture)
{
    if (capture)
        return { L"BaiZe Mic 1", L"BaiZe Mic 2 (BaiZe WDM-TO-VST)",
                 L"BaiZe Mic 3", L"BaiZe Mic 4" };
    return { L"BaiZe Play 1 (BaiZe WDM-TO-VST)", L"BaiZe Play 2",
             L"BaiZe Play 3", L"BaiZe Play 4" };
}

std::vector<WdmEndpointItem> enumerateWdmEndpointItems(bool capture)
{
    const auto names = enumerateWdmEndpoints(capture);
    std::vector<WdmEndpointItem> out;
    for (size_t i = 0; i < names.size(); ++i)
        out.push_back({ names[i], static_cast<int>(i + 1) });
    return out;
}

// Set UIPREV_DIR=v2w to render the capture direction (VST-TO-WDM) as well.
static bool previewCaptureMode()
{
    const char* d = std::getenv("UIPREV_DIR");
    return d != nullptr && juce::String(d) == "v2w";
}

class MockSelector : public WdmUi::DeviceSelector
{
public:
    bool        isCaptureDirection() const override { return previewCaptureMode(); }
    juce::String getCurrentDevice() const override
    {
        return previewCaptureMode() ? juce::String("BaiZe Mic 3") : current;
    }
    bool        setDevice(const juce::String&) override { return true; }
    juce::String getConnectionStatus() const override { return "ok"; }
    WdmMode     getMode() const override
    {
        return previewCaptureMode() ? WdmMode::IpcSharedMemory : WdmMode::WasapiExclusive;
    }
    bool        setMode(WdmMode) override { return true; }
    float       getMeterLevel(int channel) const override { return levels[channel]; }
    WdmUi::ConnectionInfo getConnectionInfo() const override { return info; }
    int         getScalePercent() const override { return scale; }
    void        setScalePercent(int p) override { scale = p; }

    juce::String current = "BaiZe Play 1 (BaiZe WDM-TO-VST)";
    float levels[2] = { 0.62f, 0.47f };
    MockSelector()
    {
        info.connected  = true;
        info.ready      = true;
        // "IPC shared memory" as UTF-8 escapes (source stays pure ASCII).
        info.modeName   = WdmUi::C("\x49\x50\x43\x20\xe5\x85\xb1\xe4\xba\xab\xe5\x86\x85\xe5\xad\x98");
        info.sampleRate = 48000;
        info.channels   = 2;
        info.latencyMs  = 25;
        info.bitsPerSample = 24;
        info.resampling    = true;    // shows the "  -  resample" suffix
        info.hostSampleRate = 44100;
    }

    WdmUi::ConnectionInfo info;
    int scale = 100;
};

// Minimal test box: isolates whether off-screen component rendering works at all.
class SolidBox : public juce::Component
{
public:
    void paint(juce::Graphics& g) override { g.fillAll(juce::Colours::red); }
};

class UiPreviewApp : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "UiPreview"; }
    const juce::String getApplicationVersion() override { return "1.0"; }
    bool moreThanOneInstanceAllowed() override { return true; }

    void initialise(const juce::String&) override
    {
        sel = std::make_unique<MockSelector>();
        ui = new WdmDeviceUi(*sel);                    // window owns it

        win = std::make_unique<juce::DocumentWindow>("UiPreview",
                                                     WdmUi::colBg,
                                                     juce::DocumentWindow::allButtons,
                                                     false);
        win->setContentOwned(ui, true);
        win->setTopLeftPosition(-10000, -10000);       // keep it off-screen
        win->setVisible(true);

        juce::Timer::callAfterDelay(400, [this] { captureAndQuit(); });
    }

    void shutdown() override {}

private:
    void captureAndQuit()
    {
        ui->refreshUi();                               // fill meter + footer once

        // sanity: does off-screen rendering work at all?
        SolidBox box;
        box.setBounds(0, 0, 64, 64);
        auto boxImg = box.createComponentSnapshot(box.getLocalBounds(), false, 1.0f);
        writePng("box_test.png", boxImg);
        dumpStats("box_test.png", boxImg);

        const juce::String pre = previewCaptureMode() ? "ui_v2w_" : "ui_";
        save(pre + "100.png", 1.0f);
        save(pre + "150.png", 1.5f);
        save(pre + "200.png", 2.0f);
        quit();
    }

    void save(const juce::String& name, float scale)
    {
        const auto img = ui->createComponentSnapshot(ui->getLocalBounds(), false, scale);
        writePng(name, img);
        dumpStats(name, img);
    }

    static void writePng(const juce::String& name, const juce::Image& img)
    {
        auto f = juce::File::getCurrentWorkingDirectory().getChildFile(name);
        if (auto fos = std::make_unique<juce::FileOutputStream>(f))
            juce::PNGImageFormat().writeImageToStream(img, *fos);
    }

    // Write how much of the image is non-transparent and a few sample colours.
    static void dumpStats(const juce::String& name, const juce::Image& img)
    {
        int nonBlank = 0;
        for (int y = 0; y < img.getHeight(); y += 3)
            for (int x = 0; x < img.getWidth(); x += 3)
                if (img.getPixelAt(x, y).getAlpha() > 0)
                    ++nonBlank;

        juce::StringArray lines;
        lines.add(name + " size=" + juce::String(img.getWidth()) + "x"
                  + juce::String(img.getHeight()) + " nonBlank=" + juce::String(nonBlank));
        auto p = [&](int x, int y) {
            if (x < img.getWidth() && y < img.getHeight())
            {
                auto c = img.getPixelAt(x, y);
                lines.add("  (" + juce::String(x) + "," + juce::String(y) + ") -> "
                          + juce::String((int)c.getRed()) + ","
                          + juce::String((int)c.getGreen()) + ","
                          + juce::String((int)c.getBlue()) + ",a"
                          + juce::String((int)c.getAlpha()));
            }
        };
        p(5, 5); p(200, 7); p(30, 14); p(110, 62); p(110, 99); p(40, 155); p(40, 238);

        // Dark (text) pixel counts in the known control text areas, to confirm
        // the selected text is drawn exactly once by the combo's internal Label.
        struct Rect { int x, y, w, h; const char* label; };
        const Rect rects[] = {
            { 126, 53, 270, 30, "modeBox-text" },
            { 126, 90, 200, 30, "devBox-text" },
            { 354, 14, 52, 30,  "scaleBox-text" },
        };
        for (auto& r : rects)
        {
            int dark = 0;
            for (int y = r.y; y < r.y + r.h; ++y)
                for (int x = r.x; x < r.x + r.w; ++x)
                {
                    auto c = img.getPixelAt(x, y);
                    if (c.getRed() < 150 && c.getGreen() < 150 && c.getBlue() < 150)
                        ++dark;
                }
            lines.add(juce::String("  ") + r.label + " dark=" + juce::String(dark));
        }

        auto f = juce::File::getCurrentWorkingDirectory().getChildFile("ui_stats.txt");
        if (auto fos = std::make_unique<juce::FileOutputStream>(f, true))
            fos->writeString(lines.joinIntoString("\n") + "\n");
    }

    std::unique_ptr<MockSelector> sel;
    WdmDeviceUi* ui = nullptr;
    std::unique_ptr<juce::DocumentWindow> win;
};

START_JUCE_APPLICATION(UiPreviewApp)
