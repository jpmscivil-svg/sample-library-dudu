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
#include "Diagnose.h"
#include "worker/WorkerMain.h"
#include "util/Platform.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_devices/juce_audio_devices.h>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>

using namespace sld;

namespace
{
std::string u8 (const juce::String& s) { return s.toStdString(); }

// L0b WP5: the audio callback is the player's render() and nothing else (L-P11).
class AuditionOut : public juce::AudioIODeviceCallback
{
public:
    explicit AuditionOut (audition::Player& p) : player (p) {}
    void audioDeviceIOCallbackWithContext (const float* const*, int, float* const* out, int numOut, int n, const juce::AudioIODeviceCallbackContext&) override
    {
        player.render (out, numOut, n);
    }
    void audioDeviceAboutToStart (juce::AudioIODevice* d) override { player.prepare (d->getCurrentSampleRate(), d->getCurrentBufferSizeSamples()); }
    void audioDeviceStopped() override {}
private:
    audition::Player& player;
};

class MainView : public juce::Component, private juce::TableListBoxModel, private juce::Timer
{
public:
    explicit MainView (app::AppModel& m, bool withAudio = true) : model (m), player (m.auditioner()), out (player)
    {
        title.setText ("Sample Library Dudu", juce::dontSendNotification);
        title.setFont (juce::FontOptions (22.0f, juce::Font::bold));
        version.setText ("0.0.2 - L0b: indexing, Discover, audition (synthetic and public test material only)", juce::dontSendNotification);
        for (auto* l : { &title, &version, &status, &worker, &count }) addAndMakeVisible (*l);
        for (auto* b : { &addSource, &setAssets, &addExport, &backup, &scan, &cancel }) addAndMakeVisible (*b);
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
        scan.onClick = [this] { startScan(); };
        cancel.onClick = [this]
        {   // N20 R21-03: during indexing Cancel stops the scan; while index changes are applied it pauses them after the
            // current batch (they resume at the next indexing or start)
            if (scanThread.joinable()) { model.cancelScan(); status.setText ("cancelling...", juce::dontSendNotification); }
            else if (model.applyStatus().running) { model.cancelApply(); status.setText ("pausing the index changes after the current batch...", juce::dontSendNotification); }
        };
        cancel.setEnabled (false);
        // Discover controls
        search.setTextToShowWhenEmpty ("Search paths (words)", juce::Colours::grey);
        search.onTextChange = [this] { requery(); };
        search.setTitle ("Search"); search.setDescription ("Words that must all occur in the file path");
        formatBox.addItemList ({ "Any format", "WAV", "AIFF", "FLAC" }, 1); formatBox.setSelectedId (1, juce::dontSendNotification);
        formatBox.onChange = [this] { requery(); }; formatBox.setTitle ("Format");
        factBox.addItemList ({ "Any measured flag", "Digital silence", "Identical channels", "Inverted copy", "Silent channel", "Flat tops", "Float", "Grid below container" }, 1);
        factBox.setSelectedId (1, juce::dontSendNotification); factBox.onChange = [this] { requery(); }; factBox.setTitle ("Measured flag");
        sameAudio.setButtonText ("Same audio only"); sameAudio.onClick = [this] { requery(); };
        for (auto* c : std::initializer_list<juce::Component*> { &search, &formatBox, &factBox, &sameAudio, &table }) addAndMakeVisible (c);
        table.setModel (this);
        table.setTitle ("Discover results"); table.setDescription ("Arrow keys move and audition; space stops or plays again");
        auto& h = table.getHeader();
        h.addColumn ("Name", 1, 300); h.addColumn ("Folder", 2, 300); h.addColumn ("Format", 3, 70); h.addColumn ("Size", 4, 90); h.addColumn ("Same audio", 5, 90);
        table.setMultipleSelectionEnabled (false);
        table.setWantsKeyboardFocus (true);
        player.gain.store (0.7f);
        if (withAudio)
        {
            const auto e = devices.initialiseWithDefaultDevices (0, 2);
            if (e.isEmpty()) devices.addAudioCallback (&out);
            else audioNote = "no audio device: " + e;
        }
        worker.setText (juce::String (model.workerStatus()) + (audioNote.isEmpty() ? juce::String() : "  |  " + audioNote), juce::dontSendNotification);
        refresh();
        requery();
        // N20 R22-06: what the owner must know after the start (e.g. a READ ONLY session on a full disk) is shown, and
        // stays in front of every later result line
        startNote = juce::String (model.startNote());
        if (startNote.isNotEmpty()) status.setText (startNote, juce::dontSendNotification);
        setSize (1100, 720);
        startTimerHz (10);
    }
    ~MainView() override { stopTimer(); devices.removeAudioCallback (&out); player.stop(); if (scanThread.joinable()) { model.cancelScan(); scanThread.join(); } }

    void refresh()
    {
        juce::String s = "Data folder: " + juce::String (model.dataDir()) + "\nRoots:\n";
        for (auto& r : model.roots()) s << "  [" << r.kind << "] " << r.path << (r.state == "ok" ? juce::String() : "  (" + juce::String (r.state) + ")") << "\n";
        rootsBox.setText (s, false);
    }

    void requery()
    {
        filter = {};
        filter.text = u8 (search.getText());
        static const char* fmts[] = { "", "wav", "aiff", "flac" };
        static const char* facts[] = { "", "digital_silence", "identical_channels", "inverted_copy", "silent_channel", "flat_top", "float", "grid_below_container" };
        filter.format = fmts[juce::jlimit (0, 3, formatBox.getSelectedId() - 1)];
        filter.fact = facts[juce::jlimit (0, 7, factBox.getSelectedId() - 1)];
        filter.duplicatesOnly = sameAudio.getToggleState();
        pages.clear();
        total = model.discoverCount (filter);
        count.setText (juce::String (total) + (total == 1 ? " file" : " files"), juce::dontSendNotification);
        table.updateContent(); table.repaint();
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (12);
        auto top = r.removeFromTop (28); title.setBounds (top.removeFromLeft (260)); version.setBounds (top);
        worker.setBounds (r.removeFromTop (20)); r.removeFromTop (6);
        auto row = r.removeFromTop (28);
        for (auto* b : { &addSource, &setAssets, &addExport, &backup, &scan, &cancel }) { b->setBounds (row.removeFromLeft (160)); row.removeFromLeft (6); }
        r.removeFromTop (6);
        rootsBox.setBounds (r.removeFromTop (70)); r.removeFromTop (6);
        auto f = r.removeFromTop (28);
        search.setBounds (f.removeFromLeft (360)); f.removeFromLeft (6);
        formatBox.setBounds (f.removeFromLeft (120)); f.removeFromLeft (6);
        factBox.setBounds (f.removeFromLeft (180)); f.removeFromLeft (6);
        sameAudio.setBounds (f.removeFromLeft (150)); count.setBounds (f);
        status.setBounds (r.removeFromBottom (22));
        r.removeFromTop (6);
        table.setBounds (r);
    }

    void paint (juce::Graphics& g) override { g.fillAll (juce::Colour (0xff1e2329)); }

    bool keyPressed (const juce::KeyPress& k) override
    {
        if (k == juce::KeyPress::spaceKey) { if (player.playing()) player.stop(); else auditionRow (table.getSelectedRow()); return true; }
        if (k == juce::KeyPress::escapeKey) { player.stop(); return true; }
        return false;
    }

    // ---- TableListBoxModel: virtualised, pages of 200 rows fetched on demand
    int getNumRows() override { return (int) std::min<std::int64_t> (total, 1 << 30); }
    void paintRowBackground (juce::Graphics& g, int row, int, int, bool selected) override
    {
        g.fillAll (selected ? juce::Colour (0xff2d5a88) : (row % 2 ? juce::Colour (0xff23292f) : juce::Colour (0xff20262c)));
    }
    void paintCell (juce::Graphics& g, int row, int col, int w, int h, bool) override
    {
        const auto* d = rowAt (row);
        if (! d) return;
        const auto slash = d->rel.find_last_of ('/');
        juce::String text;
        switch (col)
        {
            case 1: text = juce::String::fromUTF8 ((slash == std::string::npos ? d->rel : d->rel.substr (slash + 1)).c_str()); break;
            case 2: text = juce::String::fromUTF8 ((slash == std::string::npos ? std::string() : d->rel.substr (0, slash)).c_str()); break;
            case 3: text = d->format; break;
            case 4: text = juce::String ((double) d->size / 1024.0, 1) + " KB"; break;
            case 5: text = d->sameAudio > 0 ? juce::String (d->sameAudio) + " other" + (d->sameAudio > 1 ? "s" : "") : juce::String(); break;
            default: break;
        }
        g.setColour (juce::Colours::white.withAlpha (0.9f)); g.setFont (14.0f);
        g.drawText (text, 4, 0, w - 8, h, juce::Justification::centredLeft, true);
    }
    void selectedRowsChanged (int row) override { auditionRow (row); }
    juce::String getCellTooltip (int row, int) override { const auto* d = rowAt (row); return d ? juce::String::fromUTF8 (d->rel.c_str()) : juce::String(); }

private:
    const app::AppModel::DiscoverRow* rowAt (int row)
    {
        if (row < 0 || row >= total) return nullptr;
        const int page = row / 200;
        auto it = pages.find (page);
        if (it == pages.end())
        {
            if (pages.size() > 50) pages.clear();                               // bounded: at most ~10 000 rows held
            it = pages.emplace (page, model.discoverPage (filter, (std::int64_t) page * 200, 200)).first;
        }
        const auto k = (size_t) (row - page * 200);
        return k < it->second.size() ? &it->second[k] : nullptr;
    }
    void auditionRow (int row)
    {
        const auto* d = rowAt (row);
        if (! d) return;
        audition::Item it; std::string err;
        if (! model.auditionItem (d->id, it, err)) { status.setText ("cannot audition: " + juce::String (err), juce::dontSendNotification); return; }
        player.play (it);
        // prefetch the neighbours the arrow keys reach next
        std::vector<audition::Item> next;
        for (int k : { row + 1, row - 1, row + 2, row + 3 })
            if (const auto* n = rowAt (k)) { audition::Item ni; std::string e; if (model.auditionItem (n->id, ni, e)) next.push_back (ni); }
        model.auditioner().prefetch (next);
    }
    void startScan()
    {
        if (scanThread.joinable()) return;
        std::vector<std::string> ids; for (auto& r : model.roots()) if (r.kind == "source" && r.state == "ok") ids.push_back (r.id);
        if (ids.empty()) { status.setText ("no source folder to index", juce::dontSendNotification); return; }
        for (auto* b : { &addSource, &setAssets, &addExport, &scan }) b->setEnabled (false);   // no root changes while scanning
        model.beginIndexing();
        cancel.setEnabled (true);
        juce::Component::SafePointer<MainView> safe (this);
        scanThread = std::thread ([this, ids, safe]
        {
            std::string summary;
            for (auto& id : ids)
            {
                const auto r = model.scanSource (id, [this] (const scan::Progress& p)
                {
                    std::lock_guard<std::mutex> g (progressMu); progressText = juce::String (p.filesDone) + " files, " + juce::String (p.dirsDone) + " folders done";
                });
                summary += id + ": " + (r.completed ? "complete" : r.cancelled ? "cancelled" : r.offline ? "offline" : "stopped " + r.error)
                         + " (" + std::to_string (r.identified) + " new, " + std::to_string (r.unchanged) + " unchanged, " + std::to_string (r.missing) + " missing, "
                         + std::to_string (r.unsupported + r.failed + r.quarantined) + " not playable)  ";
                if (r.cancelled) break;
            }
            juce::MessageManager::callAsync ([safe, summary]
            {
                if (auto* v = safe.getComponent())
                {
                    v->scanThread.join();
                    // N20 bounded saves (design v2 4.3): applied in bounded batches on the runner thread; the window
                    // stays responsive and the timer shows the progress, then the result (R20-02/R20-05)
                    v->scanSummary = juce::String (summary);
                    v->model.requestApply();
                    v->status.setText (v->scanSummary, juce::dontSendNotification);
                    for (auto* b : { &v->addSource, &v->setAssets, &v->addExport, &v->scan }) b->setEnabled (true);
                    v->cancel.setEnabled (false);
                    v->requery();
                }
            });
        });
    }
    void timerCallback() override
    {
        if (scanThread.joinable()) { std::lock_guard<std::mutex> g (progressMu); status.setText ("indexing: " + progressText, juce::dontSendNotification); return; }
        {   // N20 bounded saves: index changes in progress (or not applied), then the result of the run once
            const auto as = model.applyStatus();
            cancel.setEnabled (as.running);                     // N20 R21-03: Cancel pauses the background apply
            cancel.setButtonText (as.running ? "Pause applying" : "Cancel indexing");   // N20 R22 nit
            if (as.running) { status.setText (juce::String (model.applyStatusText()), juce::dontSendNotification); return; }
            if (as.runs != shownApplyRuns)
            {
                shownApplyRuns = as.runs;
                const auto& f = as.last;
                const juce::String lead = startNote.isNotEmpty() ? startNote + "  | " : juce::String();
                if (f.cancelled)                                // N20 R22-01: a paused (cancelled) run is never reported as done
                    status.setText (lead + scanSummary + "  | " + juce::String (model.applyStatusText()), juce::dontSendNotification);
                else
                    status.setText (lead + scanSummary + (f.moved + f.offers > 0 ? "  | moves followed: " + juce::String (f.moved) + ", re-attach offers: " + juce::String (f.offers) : juce::String())
                                    + (f.error.empty() ? juce::String() : "  | NOT APPLIED (retried after the next indexing): " + juce::String (f.error)), juce::dontSendNotification);   // N20 R20-01
                if (f.moved + f.offers > 0) requery();
                return;
            }
        }
        const auto st = player.status();
        if (st.state == "changed" || st.state == "not playable" || st.state == "failed" || st.state == "busy")
            status.setText ("audition: " + juce::String (st.state) + (st.detail.empty() ? juce::String() : " - " + juce::String (st.detail)), juce::dontSendNotification);
    }
    void choose (const juce::String& what, std::function<void (const juce::File&)> then)
    {
        chooser = std::make_unique<juce::FileChooser> (what, juce::File(), juce::String(), true);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                              [this, then] (const juce::FileChooser& fc) { if (fc.getResult() != juce::File()) { then (fc.getResult()); refresh(); } });
    }
    void report (const fs::Status& s, const juce::String& okText)
    {
        status.setText (s.ok ? okText + (s.detail.empty() ? juce::String() : " (" + juce::String (s.detail) + ")")
                             : "refused: " + juce::String (s.error) + " " + juce::String (s.detail), juce::dontSendNotification);
    }

    app::AppModel& model;
    audition::Player player;
    AuditionOut out;
    juce::AudioDeviceManager devices;
    juce::String audioNote;
    juce::Label title, version, status, worker, count;
    juce::TextButton addSource { "Add source folder..." }, setAssets { "Set assets folder..." }, addExport { "Add export folder..." }, backup { "Back up user data" },
                     scan { "Index sources" }, cancel { "Cancel indexing" };
    juce::TextEditor rootsBox, search;
    juce::ComboBox formatBox, factBox;
    juce::ToggleButton sameAudio;
    juce::TableListBox table;
    app::AppModel::DiscoverFilter filter;
    std::int64_t total = 0;
    std::map<int, std::vector<app::AppModel::DiscoverRow>> pages;
    std::unique_ptr<juce::FileChooser> chooser;
    std::thread scanThread;
    juce::String scanSummary, startNote;
    int shownApplyRuns = 0;
    std::mutex progressMu; juce::String progressText;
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
    // L0b: index the source, list it in Discover and decode the first item in the audition worker
    std::int64_t indexed = 0, listed = 0; std::string auditionResult = "none";
    for (auto& r : m.roots())
        if (r.kind == "source" && r.state == "ok") { const auto rep = m.scanSource (r.id); indexed += rep.identified + rep.unchanged; }
    m.applyIndexEvents();
    {
        app::AppModel::DiscoverFilter all; listed = m.discoverCount (all);
        const auto page = m.discoverPage (all, 0, 1);
        if (! page.empty())
        {
            audition::Item it; std::string e;
            if (! m.auditionItem (page[0].id, it, e)) auditionResult = "item:" + e;
            else { const auto f = m.auditioner().fetch (it, 0, audition::kFirstChunkFrames, 10000); auditionResult = f.status == audition::Fetch::Ok ? "ok" : "failed:" + f.detail; }
        }
    }
    MainView v (m, false);
    const auto img = v.createComponentSnapshot (v.getLocalBounds());
    juce::MemoryOutputStream png; juce::PNGImageFormat().writeImageToStream (img, png);
    const auto wr = m.writer().createNew ("data", "selftest/main-view.png", std::vector<std::uint8_t> ((const std::uint8_t*) png.getData(), (const std::uint8_t*) png.getData() + png.getDataSize()));
    std::string be; const auto bk = m.backup (be);
    std::printf ("{\"ok\":true,\"source\":\"%s\",\"assets_inside_data_refused\":%s,\"screenshot\":%s,\"backup\":\"%s\",\"worker\":\"%s\",\"roots\":%d,\"indexed\":%lld,\"discover\":%lld,\"audition\":\"%s\"}\n",
                 srcResult.c_str(), assetsInData.ok ? "false" : "true", wr.status.ok ? "true" : "false", bk.c_str(), m.workerStatus().c_str(), (int) m.roots().size(),
                 (long long) indexed, (long long) listed, auditionResult.c_str());
    return 0;
}
} // namespace

class SampleLibraryDuduApp : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "Sample Library Dudu"; }
    const juce::String getApplicationVersion() override { return "0.0.2"; }
    bool moreThanOneInstanceAllowed() override { return false; }
    void initialise (const juce::String& cmd) override
    {
       #if JUCE_WINDOWS
        // N20 R17 (reviewer concern a): offline saved folders are probed by path at every protection check - a drive with
        // no media must fail quietly, never raise a "No disk" system dialog (the worker sets the same mode)
        SetErrorMode (SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
       #endif
        auto args = juce::StringArray::fromTokens (cmd, true); args.trim(); args.removeEmptyStrings();
        std::string dataDir = defaultDataDir();
        if (const int i = args.indexOf ("--data"); i >= 0 && i + 1 < args.size()) dataDir = args[i + 1].unquoted().toStdString();
        std::string err;
        const auto exe = u8 (juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName());
        model.backgroundApply = true;   // N20 bounded saves (design v2 4.3): index changes applied off the message thread
        if (! model.open (dataDir, exe, err))
        {
            juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon, "Sample Library Dudu",
                juce::String (err) + "\n\nNothing in the data folder was changed. For a read-only check and the safe recovery steps, run:\n"
                + "SampleLibraryDudu --diagnose \"" + juce::String (dataDir) + "\"");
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


// N19 §6 E: read-only diagnostic and recovery into a new folder (no GUI, no JUCE)
[[maybe_unused]] static int maintenance (const std::vector<std::string>& a)
{
#ifdef _WIN32
    SetErrorMode (SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);   // N20 R17 (concern a): --diagnose / --recover too
#endif
    if (a.size() >= 3 && a[1] == "--diagnose")
    {
        const auto d = app::diagnose (a[2]);
        std::printf ("%s\n", d.json.c_str());
        for (auto& x : d.advice) std::fprintf (stderr, "- %s\n", x.c_str());
        return d.healthy ? 0 : 1;
    }
    if (a.size() >= 4 && a[1] == "--recover")
    {
        const auto r = app::recoverInto (a[2], a[3]);
        std::printf ("{\"ok\":%s,\"error\":\"%s\",\"roots\":%lld}\n", r.ok ? "true" : "false", r.error.c_str(), (long long) r.rows);
        if (! r.ok) std::fprintf (stderr, "%s %s\n", r.error.c_str(), r.detail.c_str());
        return r.ok ? 0 : 1;
    }
    return -1;
}

static juce::JUCEApplicationBase* createApp() { return new SampleLibraryDuduApp(); }

[[maybe_unused]] static int entry (int argc, char** argv)
{
    if (worker::isWorkerInvocation (argc, argv)) return worker::workerMain (argc, argv);   // no JUCE, no GUI in workers
    if (argc >= 2 && std::string (argv[1]) == "--version") { std::printf ("Sample Library Dudu 0.0.2\n"); return 0; }
    { std::vector<std::string> a (argv, argv + argc); if (const int rc = maintenance (a); rc >= 0) return rc; }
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
    if (n >= 3 && (store[1] == "--diagnose" || store[1] == "--recover"))
    {
        if (GetStdHandle (STD_OUTPUT_HANDLE) == nullptr && AttachConsole (ATTACH_PARENT_PROCESS)) { FILE* f = nullptr; freopen_s (&f, "CONOUT$", "w", stdout); freopen_s (&f, "CONOUT$", "w", stderr); }
        if (const int rc = maintenance (store); rc >= 0) return rc;
    }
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
