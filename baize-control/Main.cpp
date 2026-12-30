//------------------------------------------------------------------------------
// Main.cpp - Entry point for BaiZeControl standalone desktop application
//
// Supports normal GUI launch as well as `--screenshot <path.png> [--tab 0|1]`
// for off-screen UI verification.
//------------------------------------------------------------------------------
#include <JuceHeader.h>
#include "MainComponent.h"

#include <windows.h>

class BaiZeControlApplication : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override       { return "BaiZe Control"; }
    const juce::String getApplicationVersion() override    { return BAIZE_CONTROL_VERSION; }

    bool moreThanOneInstanceAllowed() override
    {
        const wchar_t* cmd = GetCommandLineW();
        return cmd != nullptr && wcsstr(cmd, L"--screenshot") != nullptr;
    }

    void initialise(const juce::String& commandLine) override
    {
        (void)commandLine;
        const juce::StringArray args = getCommandLineParameterArray();
        const int ssIdx = args.indexOf("--screenshot");
        if (ssIdx >= 0 && ssIdx + 1 < args.size())
        {
            const juce::File outFile(args[ssIdx + 1].unquoted());
            const int tabIdx = args.indexOf("--tab");
            const int tab = (tabIdx >= 0 && tabIdx + 1 < args.size())
                                ? args[tabIdx + 1].getIntValue()
                                : 0;

            auto* comp = new MainComponent();
            comp->selectTabForPreview(tab);

            mWindow = std::make_unique<ScreenshotWindow>(comp);
            juce::Timer::callAfterDelay(250, [this, comp, outFile]() {
                comp->refreshNow(false);
                const auto img = comp->createComponentSnapshot(
                    comp->getLocalBounds(), false, 1.0f);
                outFile.getParentDirectory().createDirectory();
                juce::FileOutputStream os(outFile);
                if (os.openedOk())
                {
                    os.setPosition(0);
                    os.truncate();
                    juce::PNGImageFormat png;
                    png.writeImageToStream(img, os);
                }
                quit();
            });
            return;
        }

        mWindow = std::make_unique<MainWindow>(getApplicationName());
    }

    void shutdown() override
    {
        mWindow = nullptr;
    }

    void anotherInstanceStarted(const juce::String&) override
    {
        if (mWindow)
            mWindow->toFront(true);
    }

private:
    class ScreenshotWindow : public juce::DocumentWindow
    {
    public:
        explicit ScreenshotWindow(MainComponent* content)
            : DocumentWindow("BaiZe Control", BzUi::colBg, DocumentWindow::allButtons, false)
        {
            setContentOwned(content, true);
            setTopLeftPosition(-10000, -10000);
            setVisible(true);
        }
    };

    class MainWindow : public juce::DocumentWindow
    {
    public:
        explicit MainWindow(const juce::String& name)
            : DocumentWindow(name, BzUi::colBg, DocumentWindow::allButtons)
        {
            setUsingNativeTitleBar(true);
            setContentOwned(new MainComponent(), true);
            setResizable(true, false);
            setResizeLimits(640, 580, 1280, 1000);
            centreWithSize(getWidth(), getHeight());
            setVisible(true);
        }

        void closeButtonPressed() override
        {
            JUCEApplication::getInstance()->systemRequestedQuit();
        }
    };

    std::unique_ptr<juce::DocumentWindow> mWindow;
};

START_JUCE_APPLICATION(BaiZeControlApplication)
