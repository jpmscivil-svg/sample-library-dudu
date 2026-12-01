// SampleLibraryDudu.exe - the portable JUCE shell (L0a). `--worker <role>` runs the worker side of the process boundary
// BEFORE any JUCE/GUI initialisation; otherwise the app opens its window.
//   --data <dir>            data root (default: "<exe folder>/Sample Library Dudu Data", portable)
//   --selftest <dataDir> [sourceDir]   headless check: opens the session, registers the source, renders the main view
//                           to a PNG inside the data root (through SafeWriter) and prints a JSON summary.
#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <shellapi.h>
#endif
#include "AppModel.h"
#include "worker/WorkerMain.h"
#include "util/Platform.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <cstdio>

using namespace sld;

namespace
{
std::string u8 (const juce::String& s) { return s.toStdString(); }

class MainView : public juce::Component
{
public:
    explicit MainView (app::AppModel& m) : model (m)
    {
        title.setText ("Sample Library Dudu", juce::dontSendNotification);
        title.setFont (juce::FontOptions (22.0f, juce::Font::bold));
        version.setText ("0.0.1 - L0a foundation build", juce::dontSendNotification);
        for (auto* l : { &title, &version, &status, &worker }) addAndMakeVisible (*l);
        for (auto* b : { &addSource, &setAssets, &addExport, &backup }) addAndMakeVisible (*b);
        addAndMakeVisible (rootsBox);
        rootsBox.setMultiLine (true); rootsBox.setReadOnly (true);
        addSource.onClick = [this] { choose ("Add a source folder (read only - never written)", [this] (const juce::File& f) { report (model.addSource (u8 (f.getFullPathName())), "source added"); }); };
        setAssets.onClick = [this] { choose ("Choose the assets folder (durable; outside the app and data folders)", [this] (const juce::File& f) { report (model.setAssets (u8 (f.getFullPathName())), "assets folder set"); }); };
        addExport.onClick = [this] { choose ("Add an export folder", [this] (const juce::File& f) { report (model.addExport (u8 (f.getFullPathName())), "export folder added"); }); };
        backup.onClick = [this]
        {
            std::string err; const auto rel = model.backup (err);
            status.setText (rel.empty() ? "backup failed: " + juce::String (err) : "user data backed up: " + juce::String (rel), juce::dontSendNotification);
        };
        worker.setText (model.workerStatus(), juce::dontSendNotification);
        refresh();
        setSize (900, 560);
    }

    void refresh()
    {
        juce::String s = "Data folder: " + juce::String (model.dataDir()) + "\n\nRoots:\n";
        for (auto& r : model.roots()) s << "  [" << r.kind << "] " << r.path << (r.state == "ok" ? juce::String() : "  (" + juce::String (r.state) + ")") << "\n";
        rootsBox.setText (s, false);
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (16);
        title.setBounds (r.removeFromTop (32)); version.setBounds (r.removeFromTop (22));
        worker.setBounds (r.removeFromTop (22)); r.removeFromTop (8);
        auto row = r.removeFromTop (30);
        for (auto* b : { &addSource, &setAssets, &addExport, &backup }) { b->setBounds (row.removeFromLeft (200)); row.removeFromLeft (8); }
        r.removeFromTop (8);
        status.setBounds (r.removeFromBottom (24));
        rootsBox.setBounds (r);
    }

    void paint (juce::Graphics& g) override { g.fillAll (juce::Colour (0xff1e2329)); }

private:
    void choose (const juce::String& what, std::function<void (const juce::File&)> then)
    {
        chooser = std::make_unique<juce::FileChooser> (what, juce::File(), juce::String(), true);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                              [this, then] (const juce::FileChooser& fc) { if (fc.getResult() != juce::File()) { then (fc.getResult()); refresh(); } });
    }
    void report (const fs::Status& s, const juce::String& okText)
    {
        status.setText (s.ok ? okText : "refused: " + juce::String (s.error) + " " + juce::String (s.detail), juce::dontSendNotification);
    }

    app::AppModel& model;
    juce::Label title, version, status, worker;
    juce::TextButton addSource { "Add source folder..." }, setAssets { "Set assets folder..." }, addExport { "Add export folder..." }, backup { "Back up user data" };
    juce::TextEditor rootsBox;
    std::unique_ptr<juce::FileChooser> chooser;
};

class MainWindow : public juce::DocumentWindow
{
public:
    explicit MainWindow (app::AppModel& m) : juce::DocumentWindow ("Sample Library Dudu", juce::Colour (0xff1e2329), juce::DocumentWindow::allButtons)
    {
        setUsingNativeTitleBar (true);
        setContentOwned (new MainView (m), true);
        setResizable (true, true);
        centreWithSize (getWidth(), getHeight());
        setVisible (true);
    }
    void closeButtonPressed() override { juce::JUCEApplication::getInstance()->systemRequestedQuit(); }
};

std::string defaultDataDir()
{
    return u8 (juce::File::getSpecialLocation (juce::File::currentExecutableFile).getParentDirectory().getChildFile ("Sample Library Dudu Data").getFullPathName());
}

int selftest (const juce::StringArray& args)
{
    juce::ScopedJuceInitialiser_GUI gui;
    app::AppModel m; std::string err;
    const auto exe = u8 (juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName());
    if (! m.open (args[0].toStdString(), exe, err)) { std::printf ("{\"ok\":false,\"error\":\"%s\"}\n", err.c_str()); return 1; }
    std::string srcResult = "none";
    if (args.size() > 1) { const auto s = m.addSource (args[1].toStdString()); srcResult = s.ok ? "added" : s.error; }
    const auto assetsInData = m.setAssets (args[0].toStdString() + "/assets-inside-data");
    juce::File (args[0]).getChildFile ("assets-inside-data").deleteRecursively();
    MainView v (m);
    const auto img = v.createComponentSnapshot (v.getLocalBounds());
    juce::MemoryOutputStream png; juce::PNGImageFormat().writeImageToStream (img, png);
    const auto wr = m.writer().createNew ("data", "selftest/main-view.png", std::vector<std::uint8_t> ((const std::uint8_t*) png.getData(), (const std::uint8_t*) png.getData() + png.getDataSize()));
    std::string be; const auto bk = m.backup (be);
    std::printf ("{\"ok\":true,\"source\":\"%s\",\"assets_inside_data_refused\":%s,\"screenshot\":%s,\"backup\":\"%s\",\"worker\":\"%s\",\"roots\":%d}\n",
                 srcResult.c_str(), assetsInData.ok ? "false" : "true", wr.status.ok ? "true" : "false", bk.c_str(), m.workerStatus().c_str(), (int) m.roots().size());
    return 0;
}
} // namespace

class SampleLibraryDuduApp : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "Sample Library Dudu"; }
    const juce::String getApplicationVersion() override { return "0.0.1"; }
    bool moreThanOneInstanceAllowed() override { return false; }
    void initialise (const juce::String& cmd) override
    {
        auto args = juce::StringArray::fromTokens (cmd, true); args.trim(); args.removeEmptyStrings();
        std::string dataDir = defaultDataDir();
        if (const int i = args.indexOf ("--data"); i >= 0 && i + 1 < args.size()) dataDir = args[i + 1].unquoted().toStdString();
        std::string err;
        const auto exe = u8 (juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName());
        if (! model.open (dataDir, exe, err))
        {
            juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon, "Sample Library Dudu", juce::String (err));
            return;
        }
        window = std::make_unique<MainWindow> (model);
    }
    void shutdown() override { window.reset(); }
    void systemRequestedQuit() override { quit(); }
private:
    app::AppModel model;
    std::unique_ptr<MainWindow> window;
};

static juce::JUCEApplicationBase* createApp() { return new SampleLibraryDuduApp(); }

[[maybe_unused]] static int entry (int argc, char** argv)
{
    if (worker::isWorkerInvocation (argc, argv)) return worker::workerMain (argc, argv);   // no JUCE, no GUI in workers
    if (argc >= 2 && std::string (argv[1]) == "--version") { std::printf ("Sample Library Dudu 0.0.1\n"); return 0; }
    if (argc >= 3 && std::string (argv[1]) == "--selftest")
    {
        juce::StringArray a; for (int i = 2; i < argc; ++i) a.add (juce::String::fromUTF8 (argv[i]));
        return selftest (a);
    }
    juce::JUCEApplicationBase::createInstance = &createApp;
    return juce::JUCEApplicationBase::main (argc, (const char**) argv);
}

#if JUCE_WINDOWS
int WINAPI WinMain (HINSTANCE, HINSTANCE, LPSTR, int)
{
    // UTF-8 argv from the wide command line
    int n = 0; wchar_t** w = CommandLineToArgvW (GetCommandLineW(), &n);
    std::vector<std::string> store; std::vector<char*> argv;
    for (int i = 0; i < n; ++i) store.push_back (plat::narrow (w[i]));
    for (auto& s : store) argv.push_back (s.data());
    LocalFree (w);
    if (worker::isWorkerInvocation (n, argv.data())) return worker::workerMain (n, argv.data());
    if (n >= 2 && store[1] == "--version") return 0;
    if (n >= 3 && store[1] == "--selftest")
    {
        if (GetStdHandle (STD_OUTPUT_HANDLE) == nullptr && AttachConsole (ATTACH_PARENT_PROCESS)) { FILE* f = nullptr; freopen_s (&f, "CONOUT$", "w", stdout); }
        juce::StringArray a; for (int i = 2; i < n; ++i) a.add (juce::String::fromUTF8 (store[(size_t) i].c_str()));
        return selftest (a);
    }
    juce::JUCEApplicationBase::createInstance = &createApp;
    return juce::JUCEApplicationBase::main();
}
#else
int main (int argc, char** argv) { return entry (argc, argv); }
#endif
