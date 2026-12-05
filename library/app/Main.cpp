// SampleLibraryDudu.exe - the portable JUCE shell (L0a). `--worker <role>` runs the worker side of the process boundary
// BEFORE any JUCE/GUI initialisation; otherwise the app opens its window.
//   --data <dir>            data root (default: "<exe folder>/Sample Library Dudu Data", portable)
//   --selftest <dataDir> [sourceDir]   headless check: opens the session, registers the source, renders the main view
//                           to a PNG inside the data root (through SafeWriter) and prints a JSON summary.
#ifdef _WIN32
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <cstdlib>
#include <windows.h>
 #include <shellapi.h>
#endif
#include "AppModel.h"
#include "AsyncCount.h"
#include "Diagnose.h"
#include "kit/Draft.h"
#include "kit/Export.h"
#include "kit/Plan.h"
#include "kit/Preview.h"
#include "worker/WorkerMain.h"
#include "util/Platform.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_devices/juce_audio_devices.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <deque>
#include <map>
#include <optional>
#include <mutex>
#include <thread>

using namespace sld;

namespace
{
std::string u8 (const juce::String& s) { return s.toStdString(); }

// L0b WP5 / L0c C5: ONE audio callback serves the audition player and the kit preview (L-P11): the player renders, the
// preview adds its 17 outputs summed, and the only clamp is at the device output (counted, shown).
class AuditionOut : public juce::AudioIODeviceCallback
{
public:
    AuditionOut (audition::Player& p, kit::KitPreview& k) : player (p), preview (k) {}
    void audioDeviceIOCallbackWithContext (const float* const*, int, float* const* out, int numOut, int n, const juce::AudioIODeviceCallbackContext&) override
    {
        player.render (out, numOut, n);
        preview.renderAdd (out, numOut, n);
        clamped.fetch_add (kit::clampDeviceOutput (out, numOut, n), std::memory_order_relaxed);
    }
    void audioDeviceAboutToStart (juce::AudioIODevice* d) override
    {
        player.prepare (d->getCurrentSampleRate(), d->getCurrentBufferSizeSamples());
        // B2-19: the device manager has stopped the callback (audioDeviceStopped cleared the flag) before it calls this
        std::string e;
        if (preview.prepare (d->getCurrentSampleRate(), d->getCurrentBufferSizeSamples(), e)) preview.setDeviceRunning (true);
    }
    void audioDeviceStopped() override { preview.setDeviceRunning (false); }
    std::atomic<std::int64_t> clamped { 0 };
private:
    audition::Player& player;
    kit::KitPreview& preview;
};

// ---- L0c Health panel: read-only overview; the only actions are resolving a re-attach offer and Refresh
class HealthView : public juce::Component
{
public:
    explicit HealthView (app::AppModel& m) : model (m)
    {
        text.setMultiLine (true); text.setReadOnly (true); text.setTitle ("Health"); text.setDescription ("What needs your attention");
        for (auto* c : std::initializer_list<juce::Component*> { &text, &refreshB, &acceptB, &dismissB, &offerBox }) addAndMakeVisible (c);
        refreshB.onClick = [this] { refresh(); };
        acceptB.onClick = [this] { resolve (true); }; dismissB.onClick = [this] { resolve (false); };
        offerBox.setTitle ("Re-attach offer");
    }
    void refresh()
    {
        const auto h = model.health();
        juce::String s;
        if (! h.error.empty()) s << "Health: " << h.error << "\n";
        s << "WHAT TO DO\n"; for (auto& a : h.advice) s << "- " << juce::String::fromUTF8 (a.c_str()) << "\n";
        if (h.advice.empty()) s << "- nothing needs your attention\n";
        s << "\nSOURCES\n";
        for (auto& r : h.roots) if (r.kind == "source") s << "  " << juce::String::fromUTF8 (r.path.c_str()) << "  [" << r.state << "]  " << r.present << " playable, " << r.missing << " missing, " << r.notPlayable << " not playable\n";
        s << "\nSAME AUDIO: " << h.duplicateAudio << " sounds in " << h.duplicateFiles << " files\nMEASURED FLAGS:";
        for (auto& [k, v] : h.facts) if (v) s << "  " << k << " " << v;
        s << "\nQUARANTINE (" << h.quarantineTotal << ")\n";
        for (auto& q : h.quarantine) s << "  " << juce::String::fromUTF8 (q.location.c_str()) << ": " << q.op << " " << q.reason << "\n";
        s << "\nEXPORTS THAT FAILED VERIFICATION - NOT USABLE (" << h.invalidTotal << ")\n";
        for (auto& p : h.invalidPublications) s << "  " << juce::String::fromUTF8 (p.absPath.c_str()) << " (" << p.reason << ")\n";
        s << "\nBACKUPS: " << h.backups << "\n";
        text.setText (s, false);
        offerBox.clear (juce::dontSendNotification); offers.clear();
        for (auto& o : h.offers) { offers.push_back (o.id); offerBox.addItem (juce::String::fromUTF8 ((o.location + " (" + o.reason + ")").c_str()), (int) offers.size()); }
        offerBox.setTextWhenNothingSelected (h.offersTotal ? juce::String (h.offersTotal) + " re-attach offer(s)" : "no re-attach offers");
    }
    void resized() override
    {
        auto r = getLocalBounds();
        auto top = r.removeFromTop (28); refreshB.setBounds (top.removeFromLeft (90));
        auto o = r.removeFromBottom (28); acceptB.setBounds (o.removeFromRight (90)); dismissB.setBounds (o.removeFromRight (90)); offerBox.setBounds (o);
        r.removeFromBottom (4); text.setBounds (r.reduced (0, 4));
    }
    std::function<void (const juce::String&)> onStatus;
private:
    void resolve (bool accept)
    {
        const int i = offerBox.getSelectedId() - 1;
        if (i < 0 || i >= (int) offers.size()) return;
        const auto r = model.resolveOffer (offers[(size_t) i], accept);
        if (onStatus) onStatus (r.ok ? (accept ? "re-attached" : "offer dismissed") : "not done: " + juce::String (r.message));
        refresh();
    }
    app::AppModel& model;
    juce::TextEditor text;
    juce::TextButton refreshB { "Refresh" }, acceptB { "Re-attach" }, dismissB { "Dismiss" };
    juce::ComboBox offerBox;
    std::vector<std::int64_t> offers;
};

// ---- L0c Kit Builder panel: a draft in user data, pads, preview through the shared callback, export
// built-in deterministic groove patterns (16 steps; lanes by role) - no files
struct GroovePattern { const char* name; const char* kick; const char* snare; const char* hat; };
const GroovePattern kGrooves[] = {
    { "Four on the floor", "x...x...x...x...", "....x.......x...", "x.x.x.x.x.x.x.x." },
    { "Backbeat",          "x.......x.x.....", "....x.......x...", "x.x.x.x.x.x.x.x." },
    { "Half time",         "x.........x.....", "........x.......", "x.x.x.x.x.x.x.x." },
    { "Sixteenths",        "x.....x...x.....", "....x.......x...", "xxxxxxxxxxxxxxxx" } };

class KitView : public juce::Component, private juce::Timer, private juce::HighResolutionTimer
{
public:
    KitView (app::AppModel& m, kit::KitPreview& kp) : model (m), preview (kp)
    {
        for (auto* c : std::initializer_list<juce::Component*> { &draftBox, &newB, &undoB, &saveB, &loadB, &exportB, &pageBox, &assignB, &clearB, &popB, &planB, &beyondB, &info, &grooveBox, &grooveB, &bpm })
            addAndMakeVisible (c);
        for (auto& g : kGrooves) grooveBox.addItem (g.name, grooveBox.getNumItems() + 1);
        grooveBox.setSelectedId (1, juce::dontSendNotification); grooveBox.setTitle ("Groove pattern");
        bpm.setRange (60, 180, 1); bpm.setValue (100, juce::dontSendNotification); bpm.setTextValueSuffix (" BPM"); bpm.setTitle ("Groove tempo");
        bpm.setSliderStyle (juce::Slider::LinearBar);
        grooveB.setClickingTogglesState (true);
        grooveB.onClick = [this] { groove (grooveB.getToggleState()); };
        draftBox.setTitle ("Kit"); pageBox.setTitle ("Pad page"); info.setTitle ("Kit details"); info.setDescription ("Pads, layers, fidelity notes and reports");
        setWantsKeyboardFocus (true);
        for (int i = 0; i < 16; ++i) { auto* b = pads.add (new juce::TextButton()); addAndMakeVisible (b); b->onClick = [this, i] { padClicked (i); }; b->setTitle ("Pad"); }
        info.setMultiLine (true); info.setReadOnly (true);
        draftBox.onChange = [this] { open (draftIds.empty() || draftBox.getSelectedId() < 1 ? 0 : draftIds[(size_t) draftBox.getSelectedId() - 1]); };
        newB.onClick = [this] { if (busy) { say ("busy - wait for the current kit job to finish"); return; } std::int64_t id = 0; std::string e; if (kit::Draft::create (model.userData(), "Kit " + juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H.%M.%S").toStdString(), id, e)) { listDrafts(); open (id); } else say ("new kit: " + e); };
        undoB.onClick = [this] { if (! loaded) return; std::string why; if (! draft.undo (&why)) say (why); draft.gestureEnd(); show(); };
        saveB.onClick = [this] { flush (true); };
        loadB.onClick = [this] { loadPreview(); };
        exportB.onClick = [this] { exportKit(); };
        pageBox.addItemList ({ "Pads 1-16", "Pads 17-32", "Pads 33-48", "Pads 49-64" }, 1); pageBox.setSelectedId (1, juce::dontSendNotification);
        pageBox.onChange = [this] { show(); };
        assignB.onClick = [this] { if (selectedRow) assign (*selectedRow); };
        clearB.onClick = [this] { edit (draft.clearPad (selectedPad)); };
        popB.onClick = [this] { if (loaded && draft.kit().pads[(size_t) selectedPad].used) edit (draft.removeLayer (selectedPad, (int) draft.kit().pads[(size_t) selectedPad].layers.size() - 1)); };
        planB.onClick = [this] { if (planRows) planFromResults (planRows()); };
        beyondB.setButtonText ("Beyond v1"); beyondB.onClick = [this] { if (loaded) edit (draft.setBeyondV1 (beyondB.getToggleState())); };
        listDrafts();
        show();
        juce::Timer::startTimer (100);
    }
    // SLD-G2a-001: a quit's bounded step. The draft is saved FIRST (G2S-04: the job works on copies and its result can
    // only arrive on this thread, so nothing can change the draft afterwards); then the job is cancelled and waited for
    // at most `ms`. "" = done; otherwise what is still running (nothing destroyed; the caller ends the process).
    std::string quiesce (int ms)
    {
        juce::HighResolutionTimer::stopTimer();
        juce::Timer::stopTimer();
        cancel.store (true);
        saveAtClose();
        const auto until = juce::Time::getMillisecondCounterHiRes() + (double) std::max (0, ms);
        while (jobRunning.load() && juce::Time::getMillisecondCounterHiRes() < until) std::this_thread::sleep_for (std::chrono::milliseconds (5));
        if (jobRunning.load()) return "Kit Builder job still running (the draft was saved)";
        if (loader.joinable()) loader.join();
        return {};
    }
    ~KitView() override
    {
        juce::HighResolutionTimer::stopTimer();                 // blocks until a running groove callback has returned
        juce::Timer::stopTimer();
        cancel.store (true); if (loader.joinable()) loader.join();   // B2-09: the job observes the cancel within one worker call
        saveAtClose();
    }
    void saveAtClose()
    {
        if (savedAtClose) return;
        savedAtClose = true;
        if (loaded)
        {   // save on close; a failure is never silent (B2-05): it goes into a problem report in the data folder
            std::string e;
            if (! draft.flush (model.userData(), juce::Time::currentTimeMillis(), true, e)) { std::string re; (void) model.writeErrorReport ({ "kit NOT saved at close: " + e }, re); }
        }
    }
    void setSelectedRow (const app::AppModel::DiscoverRow* r) { if (r) selectedRowValue = *r; selectedRow = r ? &selectedRowValue : nullptr; }
    void assignSelected() { if (selectedRow) assign (*selectedRow); else say ("select a file in Discover first"); }
    std::function<std::vector<app::AppModel::DiscoverRow>()> planRows;   // the current Discover results (bounded)
    std::function<double()> deviceRate;                                   // the open device's rate (0 = none)
    std::function<void (const juce::String&)> onStatus;
    void resized() override
    {
        auto r = getLocalBounds();
        auto a = r.removeFromTop (28); draftBox.setBounds (a.removeFromLeft (r.getWidth() - 3 * 64)); for (auto* b : { &newB, &undoB, &saveB }) b->setBounds (a.removeFromLeft (64));
        r.removeFromTop (4);
        auto b = r.removeFromTop (28); pageBox.setBounds (b.removeFromLeft (120)); beyondB.setBounds (b.removeFromLeft (100)); loadB.setBounds (b.removeFromLeft (90)); exportB.setBounds (b);
        r.removeFromTop (4);
        auto grid = r.removeFromTop (std::min (r.getWidth(), 240));
        const int cw = grid.getWidth() / 4, ch = grid.getHeight() / 4;
        for (int i = 0; i < 16; ++i) pads[i]->setBounds (grid.getX() + (i % 4) * cw + 2, grid.getY() + (3 - i / 4) * ch + 2, cw - 4, ch - 4);
        r.removeFromTop (4);
        auto c = r.removeFromTop (28); assignB.setBounds (c.removeFromLeft (150)); popB.setBounds (c.removeFromLeft (110)); clearB.setBounds (c);
        r.removeFromTop (4); planB.setBounds (r.removeFromTop (28)); r.removeFromTop (4);
        auto g = r.removeFromTop (28); grooveB.setBounds (g.removeFromLeft (90)); grooveBox.setBounds (g.removeFromLeft (g.getWidth() / 2)); bpm.setBounds (g);
        r.removeFromTop (4);
        info.setBounds (r);
    }
    // computer keyboard plays the visible page: rows 1 2 3 4 / Q W E R / A S D F / Z X C V (top row = top pads)
    bool keyPressed (const juce::KeyPress& k) override
    {
        static const char* rows[] = { "zxcv", "asdf", "qwer", "1234" };            // bottom row = pads 1-4
        const auto c = (char) juce::CharacterFunctions::toLowerCase ((juce::juce_wchar) k.getTextCharacter());
        for (int r = 0; r < 4; ++r) for (int i = 0; i < 4; ++i) if (rows[r][i] == c) { padClicked (r * 4 + i); return true; }
        if (k == juce::KeyPress ('z', juce::ModifierKeys::commandModifier, 0)) { undoB.triggerClick(); return true; }
        return false;
    }
private:
    void say (const juce::String& s) { if (onStatus) onStatus (s); }
    // B2-16: worker work (re-identification, decoding) runs on ONE job thread, never on the message thread; the result is
    // applied on the message thread. Cancelled when the panel closes.
    bool runJob (std::function<void()> work, std::function<void()> done)
    {
        if (busy) { say ("busy - wait for the current kit job to finish"); return false; }
        if (loader.joinable()) loader.join();
        busy = true; cancel.store (false); jobRunning.store (true);
        juce::Component::SafePointer<KitView> safe (this);
        const auto startedOn = loaded ? draft.id() : (std::int64_t) 0;   // B3-15: a result belongs to the kit the job started on
        loader = std::thread ([safe, startedOn, running = &jobRunning, work = std::move (work), done = std::move (done)]
        {
            work();
            running->store (false);                             // SLD-G2a-001: seen by quiesce() without joining
            juce::MessageManager::callAsync ([safe, startedOn, done]
            {
                auto* v = safe.getComponent();
                if (v == nullptr) return;
                v->busy = false;
                if ((v->loaded ? v->draft.id() : (std::int64_t) 0) != startedOn) { v->say ("a kit job finished after its kit was closed: its result was not applied"); return; }
                done();
            });
        });
        return true;
    }
    void listDrafts()
    {
        draftBox.clear (juce::dontSendNotification); draftIds.clear();
        for (auto& d : kit::Draft::list (model.userData())) { draftIds.push_back (d.id); draftBox.addItem (juce::String::fromUTF8 (d.name.c_str()) + "  (" + juce::String (d.pads) + " pads)", (int) draftIds.size()); }
        draftBox.setTextWhenNothingSelected (draftIds.empty() ? "no kit yet - New" : "choose a kit");
    }
    void open (std::int64_t id)
    {
        if (busy)
        {   // B3-15: never switch kits under a running job (its result would land on the other kit)
            say ("busy - wait for the current kit job to finish before opening another kit");
            for (size_t i = 0; i < draftIds.size(); ++i) if (loaded && draftIds[i] == draft.id()) draftBox.setSelectedId ((int) i + 1, juce::dontSendNotification);
            return;
        }
        if (loaded) flush (true);
        loaded = false;
        if (id <= 0) { show(); return; }
        std::vector<kit::DraftIssue> iss; std::string e;
        if (! draft.load (model.userData(), id, iss, e)) { say ("cannot open the kit: " + juce::String (e)); return; }
        loaded = true; selectedPad = 0; beyondB.setToggleState (draft.beyondV1(), juce::dontSendNotification);
        for (size_t i = 0; i < draftIds.size(); ++i) if (draftIds[i] == id) draftBox.setSelectedId ((int) i + 1, juce::dontSendNotification);
        say ("kit opened" + (iss.empty() ? juce::String() : ": " + juce::String ((int) iss.size()) + " note(s) - see the panel"));
        notes = iss;
        show();
    }
    void edit (const std::string& refusal)
    {
        if (! refusal.empty()) { say ("not changed: " + juce::String::fromUTF8 (refusal.c_str())); return; }
        draft.gestureEnd(); show();
    }
    void flush (bool force)
    {
        if (! loaded) return;
        std::string e;
        if (! draft.flush (model.userData(), juce::Time::currentTimeMillis(), force, e)) say ("NOT SAVED: " + juce::String (e));
        else if (force) say ("kit saved (" + juce::String (draft.lastCommitMicros() / 1000.0, 1) + " ms)");
    }
    int padIndex (int button) const { return (pageBox.getSelectedId() - 1) * 16 + button; }
    void padClicked (int button)
    {
        selectedPad = padIndex (button);
        if (loaded && draft.kit().pads[(size_t) selectedPad].used && ! draft.kit().pads[(size_t) selectedPad].notes.empty())
            preview.noteOn (draft.kit().pads[(size_t) selectedPad].notes[0].note, 100);   // plays the loaded preview
        show();
    }
    void assign (const app::AppModel::DiscoverRow& row)
    {
        if (! loaded) { say ("open or create a kit first"); return; }
        // C2: the worker re-identifies the file now; it must still be the audio shown in Discover
        auto c = std::make_shared<kit::SampleChoice>(); c->rootId = row.rootId; c->rel = row.rel; c->absPath = kit::absPathIn (model.registry(), row.rootId, row.rel);
        c->role = model.labelOf (row).role;
        auto id = std::make_shared<kit::SampleIdentity>();
        const int pad = selectedPad; const auto want = row.pcmId;
        say ("checking the file...");
        runJob ([this, c, id] { *id = kit::identify (model.pool(), model.registry(), c->absPath, true, &cancel); },
                [this, c, id, pad, want]
                {
                    if (! id->ok) { say ("not assigned: " + juce::String (id->error)); return; }
                    if (id->pcmId != want) { say ("not assigned: the file changed since it was indexed - re-scan"); return; }
                    c->contentHash = id->contentHash; c->pcmId = id->pcmId;
                    edit (draft.assign (pad, -1, *c));
                });
    }
    void planFromResults (const std::vector<app::AppModel::DiscoverRow>& rows)
    {
        if (! loaded) { say ("open or create a kit first"); return; }
        const auto items = model.groupItems (rows);
        if (items.empty()) { say ("nothing to plan: Discover shows no playable files"); return; }
        struct Job { std::string root; std::vector<organise::GroupItem> items; organise::KitPlan plan; kit::LayerIds ids; };
        auto jobs = std::make_shared<std::vector<Job>>();
        std::map<std::string, std::vector<organise::GroupItem>> byRoot;
        for (auto& it : items) for (auto& r : rows) if (r.id == it.id) byRoot[r.rootId].push_back (it);
        organise::PlanOptions opt;
        // B2-15: the stretch report at the device's rate, and never above 44.1 kHz (the lowest common rate: the worst case)
        const double dr = deviceRate ? deviceRate() : 0.0; opt.deviceRate = dr > 0 ? std::min (dr, 44100.0) : 44100.0;
        for (auto& [root, its] : byRoot) jobs->push_back ({ root, its, organise::planKit (its, opt), {} });
        say ("kit from results: checking " + juce::String ((int) items.size()) + " files...");
        runJob ([this, jobs] { for (auto& j : *jobs) { j.ids = kit::identifyPlan (j.plan, j.items, j.root, model.pool(), model.registry(), &cancel); if (j.ids.cancelled) return; } },
                [this, jobs]
                {
                    juce::String report; int padsMade = 0, start = 0;
                    for (int p = 0; p < sd::kMaxPads; ++p) if (draft.kit().pads[(size_t) p].used) start = p + 1;
                    for (auto& j : *jobs)
                    {
                        if (j.ids.cancelled) { say ("kit from results: cancelled"); return; }
                        const auto rep = kit::applyPlan (draft, j.plan, j.items, j.root, model.registry(), j.ids, start + padsMade);
                        padsMade += rep.pads;
                        for (auto& r : j.plan.report) report << r.code << ": " << juce::String::fromUTF8 (r.where.c_str()) << " - " << juce::String::fromUTF8 (r.detail.c_str()) << "\n";
                        for (auto& i : rep.issues) report << i.code << ": " << juce::String::fromUTF8 (i.where.c_str()) << " - " << juce::String::fromUTF8 (i.detail.c_str()) << "\n";
                    }
                    draft.gestureEnd();
                    planReport = report;
                    say ("kit from results: " + juce::String (padsMade) + " pad(s) made" + (report.isEmpty() ? juce::String() : " - see the report in the panel"));
                    show();
                });
    }
    void loadPreview()
    {
        if (! loaded || busy) return;
        flush (true);
        std::vector<kit::DraftIssue> bi;
        auto k = std::make_shared<sd::Kit> (draft.build (model.registry(), bi));
        auto keep = preview.current();
        const auto budget = preview.budget() - std::min (preview.budget(), preview.retiredBytes());
        preview.beginLoad();                                            // B2-01: the cache gives up the preview's share first
        auto L = std::make_shared<kit::PreviewLoad>();
        say ("loading the kit preview...");
        if (! runJob ([this, k, keep, budget, L] { *L = kit::loadPreview (model.pool(), model.registry(), *k, keep, budget, &cancel); },
                      [this, k, L, bi]
                      {
                          std::string e; const int notLoaded = L->notLoaded; auto issues = L->issues; for (auto& b : bi) issues.push_back (b);
                          const bool ok = preview.publish (*k, std::move (*L), e);   // endLoad on failure / cancel
                          notes = issues;
                          say (ok ? "preview ready: " + juce::String (notLoaded) + " layer(s) not loaded (see the panel); aux outputs summed in preview" : "preview not loaded: " + juce::String (e));
                          show();
                      }))
            preview.endLoad();
    }
    void exportKit()
    {
        if (! loaded) return;
        std::string exportRoot; for (auto& r : model.roots()) if (r.kind == "export" && r.state == "ok") exportRoot = r.id;
        if (exportRoot.empty()) { say ("add an export folder first"); return; }
        flush (true);
        std::vector<kit::DraftIssue> bi; const auto k = draft.build (model.registry(), bi);
        if (! bi.empty()) { say ("not exported: " + juce::String ((int) bi.size()) + " sample(s) offline"); return; }
        const auto name = kit::Draft::list (model.userData()).empty() ? std::string ("Kit") : k.name.toStdString();
        const auto folder = juce::File::createLegalFileName (juce::String::fromUTF8 (name.c_str())).toStdString() + " " + juce::Time::getCurrentTime().formatted ("%Y%m%d-%H%M%S").toStdString();
        // B4-06: the export (worker re-identification of every sample) runs on the job thread, cancellable
        auto kp = std::make_shared<sd::Kit> (k); auto r = std::make_shared<kit::ExportResult>();
        say ("exporting ...");
        runJob ([this, kp, r, exportRoot, folder]
                {
                    kit::Exporter ex (model.registry(), model.writer(), model.pool(), "data");
                    ex.wait = { &cancel, 30000 };
                    *r = ex.collected (*kp, exportRoot, folder);
                },
                [this, r] { say (r->ok ? "exported (collected): " + juce::String::fromUTF8 (r->mainAbs.c_str()) : "not exported: " + juce::String (r->issues.empty() ? std::string ("failed") : r->issues[0].code + " " + r->issues[0].detail)); });
    }
    void show()
    {
        for (int i = 0; i < 16; ++i)
        {
            const int p = padIndex (i);
            const auto& P = draft.kit().pads[(size_t) p];
            pads[i]->setButtonText (juce::String (p + 1) + (loaded && P.used ? "\n" + P.name + " (" + juce::String ((int) P.layers.size()) + ")" : juce::String()));
            pads[i]->setToggleState (p == selectedPad, juce::dontSendNotification);
            pads[i]->setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xff2d5a88));
        }
        juce::String s;
        if (loaded)
        {
            const auto& P = draft.kit().pads[(size_t) selectedPad];
            s << "Pad " << (selectedPad + 1) << (P.used ? ": " + P.name : juce::String (": empty")) << "\n";
            if (P.used) for (size_t l = 0; l < P.layers.size(); ++l) s << "  layer " << (int) (l + 1) << ": " << juce::File (P.layers[l].sample.absPath).getFileName() << "  vel " << P.layers[l].velLo << "-" << P.layers[l].velHi << "\n";
            s << "Undo steps: " << draft.undoDepth() << "   Preview: " << juce::String ((double) preview.pinnedBytes() / 1048576.0, 1) << " MB of the 256 MB audition budget\n";
            for (auto& f : draft.fidelity (model.registry())) s << "fidelity - " << juce::String::fromUTF8 (f.where.c_str()) << ": " << juce::String::fromUTF8 (f.detail.c_str()) << "\n";
            for (auto& n : notes) s << n.code << " - " << juce::String::fromUTF8 (n.where.c_str()) << " " << juce::String::fromUTF8 (n.detail.c_str()) << "\n";
            if (planReport.isNotEmpty()) s << "\nKIT FROM RESULTS\n" << planReport;
        }
        else s << "Open or create a kit. Select a file in Discover, a pad here, then 'Assign file to pad'.";
        info.setText (s, false);
    }
    // groove audition: a deterministic pattern drives the preview (lanes by role; a ~1 ms timer thread, never the audio thread)
    void groove (bool on)
    {
        juce::HighResolutionTimer::stopTimer();
        if (! on || ! loaded) { grooveB.setToggleState (false, juce::dontSendNotification); return; }
        const auto roles = kit::padRoles (draft);
        auto lane = [&] (const char* role, int fallback)
        {
            for (auto& [p, r] : roles) if (r == role && draft.kit().pads[(size_t) p].used && ! draft.kit().pads[(size_t) p].notes.empty()) return draft.kit().pads[(size_t) p].notes[0].note;
            const auto& P = draft.kit().pads[(size_t) fallback];
            return P.used && ! P.notes.empty() ? P.notes[0].note : -1;
        };
        notesK = lane ("Kick", 0); notesS = lane ("Snare", 1); notesH = lane ("Hi-Hat Closed", 2);
        pattern = juce::jlimit (0, 3, grooveBox.getSelectedId() - 1);
        stepMs = 60000.0 / bpm.getValue() / 4.0; step = 0; nextAt = juce::Time::getMillisecondCounterHiRes();
        say ("groove: " + juce::String (kGrooves[pattern].name) + " (load the preview first; lanes: Kick, Snare, Hi-Hat Closed pads)");
        juce::HighResolutionTimer::startTimer (1);
    }
    void hiResTimerCallback() override
    {
        const double now = juce::Time::getMillisecondCounterHiRes();
        if (now < nextAt) return;
        if (! preview.deviceRunning()) { nextAt = now + stepMs; return; }   // B3-02: no device (studio mode) - nothing queues
        const auto& g = kGrooves[pattern]; const int i = step % 16;
        if (g.kick[i] == 'x' && notesK >= 0) preview.noteOn (notesK, 110);
        if (g.snare[i] == 'x' && notesS >= 0) preview.noteOn (notesS, 100);
        if (g.hat[i] == 'x' && notesH >= 0) preview.noteOn (notesH, i % 4 == 0 ? 90 : 60);
        ++step; nextAt += stepMs;
        if (now - nextAt > 100) nextAt = now;                   // after a stall: no burst of late steps
    }
    void timerCallback() override
    {
        flush (false);                                          // debounced: at most one commit per 500 ms
        if (++ticks % 3 == 0) preview.tick();                   // retired preview snapshots freed (~250 ms)
    }
    app::AppModel& model; kit::KitPreview& preview;
    kit::Draft draft; bool loaded = false; int selectedPad = 0; int ticks = 0;
    std::vector<std::int64_t> draftIds; std::vector<kit::DraftIssue> notes; juce::String planReport;
    app::AppModel::DiscoverRow selectedRowValue; const app::AppModel::DiscoverRow* selectedRow = nullptr;
    juce::ComboBox draftBox, pageBox;
    juce::TextButton newB { "New" }, undoB { "Undo" }, saveB { "Save" }, loadB { "Preview" }, exportB { "Export collected" }, assignB { "Assign file to pad" },
                     clearB { "Clear pad" }, popB { "Remove layer" }, planB { "Kit from Discover results (grouped)" };
    juce::ToggleButton beyondB;
    juce::OwnedArray<juce::TextButton> pads;
    juce::TextEditor info;
    std::atomic<bool> cancel { false };
    std::thread loader; bool busy = false; std::atomic<bool> jobRunning { false }; bool savedAtClose = false;
    juce::ComboBox grooveBox; juce::TextButton grooveB { "Groove" }; juce::Slider bpm;
    std::atomic<int> notesK { -1 }, notesS { -1 }, notesH { -1 };
    int pattern = 0, step = 0; double stepMs = 150, nextAt = 0;
};

class MainView : public juce::Component, private juce::TableListBoxModel, private juce::Timer
{
public:
    explicit MainView (app::AppModel& m, bool withAudio = true) : model (m), player (m.auditioner()), preview (m.auditionCache()), out (player, preview), kitView (m, preview), healthView (m)
    {
        title.setText ("Sample Library Dudu", juce::dontSendNotification);
        title.setFont (juce::FontOptions (22.0f, juce::Font::bold));
        version.setText ("0.0.3 - L0c: Organise, Kit Builder, Health (synthetic and public test material only)", juce::dontSendNotification);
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
            if (model.scanning()) { model.cancelScan(); status.setText ("cancelling...", juce::dontSendNotification); }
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
        // ---- L0d similarity
        aspectBox.addItemList ({ "Overall", "Timbre", "Envelope", "Pitch" }, 1); aspectBox.setSelectedId (1, juce::dontSendNotification); aspectBox.setTitle ("Similar by");
        sameFam.setButtonText ("Same family");
        simB.onClick = [this] { similarToSelected(); };
        likeB.onClick = [this] { chooseFile ("A sound to compare with (read only - not added to the library)", [this] (const juce::File& f) { likeFile (f); }); };
        backB.onClick = [this] { simMode = false; requery(); };
        studioB.setClickingTogglesState (true);
        studioB.setTooltip ("Studio mode: releases the audio device for your DAW (audition and preview stop)");
        studioB.onClick = [this] { studio (studioB.getToggleState()); };
        reportB.onClick = [this]
        {
            std::string e; const auto path = model.writeErrorReport (std::vector<std::string> (messages.begin(), messages.end()), e);
            status.setText (path.empty() ? "report not written: " + juce::String (e) : "problem report written (nothing was sent): " + juce::String (path), juce::dontSendNotification);
        };
        gainS.setRange (0.0, 1.0, 0.01); gainS.setSliderStyle (juce::Slider::LinearBar); gainS.setTitle ("Audition level");
        gainS.setValue (model.gainSetting(), juce::dontSendNotification);
        // B3-19: the setting is written once per gesture (drag end), not on every step of a drag
        gainS.onValueChange = [this] { player.gain.store ((float) gainS.getValue()); if (! gainS.isMouseButtonDown()) saveGain(); };
        gainS.onDragEnd = [this] { saveGain(); };
        for (auto* c : std::initializer_list<juce::Component*> { &simB, &likeB, &backB, &aspectBox, &sameFam, &studioB, &reportB, &gainS, &discoverB, &menuB }) addAndMakeVisible (c);
        menuB.onClick = [this] { showMenu(); }; menuB.setTooltip ("Folders, backup, archive and the other actions");
        discoverB.setClickingTogglesState (true);
        discoverB.onClick = [this] { if (discoverB.getToggleState()) { kitB.setToggleState (false, juce::dontSendNotification); healthB.setToggleState (false, juce::dontSendNotification); } panels(); resized(); };
        search.setTitle ("Search"); formatBox.setTitle ("Format"); factBox.setTitle ("Measured flag"); tagText.setTitle ("Tag"); collText.setTitle ("Collection");
        ratingBox.setTitle ("Rating"); rootsBox.setTitle ("Folders"); rootsBox.setDescription ("The data folder and the registered folders");
        table.setTitle ("Discover results"); table.setDescription ("Arrow keys move and audition; space stops or plays again");
        auto& h = table.getHeader();
        h.addColumn ("Name", 1, 300); h.addColumn ("Folder", 2, 300); h.addColumn ("Format", 3, 70); h.addColumn ("Size", 4, 90); h.addColumn ("Same audio", 5, 90); h.addColumn ("Why similar", 6, 260);
        table.setMultipleSelectionEnabled (true);                 // L0c: edits apply to every selected row, each with its outcome
        // ---- L0c Organise toolbar
        ratingBox.addItemList ({ "Rate...", "0", "1", "2", "3", "4", "5" }, 1); ratingBox.setSelectedId (1, juce::dontSendNotification);
        ratingBox.onChange = [this] { if (ratingBox.getSelectedId() > 1) { editReport (model.setItemField (selectedRows(), app::AppModel::ItemField::Rating, ratingBox.getSelectedId() - 2)); ratingBox.setSelectedId (1, juce::dontSendNotification); } };
        favB.onClick = [this] { editReport (model.setItemField (selectedRows(), app::AppModel::ItemField::Favourite, 1, scope())); };
        archB.onClick = [this] { editReport (model.setItemField (selectedRows(), app::AppModel::ItemField::Archived, 1)); };
        protB.onClick = [this] { editReport (model.setItemField (selectedRows(), app::AppModel::ItemField::Protected, 1, scope())); };
        tagB.onClick = [this] { if (tagText.getText().isNotEmpty()) editReport (model.tagItems (selectedRows(), u8 (tagText.getText()), true, scope())); };
        collB.onClick = [this] { if (collText.getText().isNotEmpty()) editReport (model.collectItems (selectedRows(), u8 (collText.getText()), true, scope())); };
        thisFile.setButtonText ("This file only"); thisFile.setTooltip ("Off: the edit follows the audio wherever it is. On: only this file at this place (it is re-checked first).");
        showArch.setButtonText ("Show archived"); showArch.onClick = [this] { requery(); };
        tagText.setTextToShowWhenEmpty ("tag", juce::Colours::grey); collText.setTextToShowWhenEmpty ("collection", juce::Colours::grey);
        for (auto* c : std::initializer_list<juce::Component*> { &ratingBox, &favB, &archB, &protB, &tagText, &tagB, &collText, &collB, &thisFile, &showArch, &kitB, &healthB, &removeB, &restoreB, &kitView, &healthView })
            addAndMakeVisible (c);
        kitB.setClickingTogglesState (true); healthB.setClickingTogglesState (true); kitB.setToggleState (true, juce::dontSendNotification);
        kitB.onClick = [this] { if (kitB.getToggleState()) healthB.setToggleState (false, juce::dontSendNotification); else if (! compact()) healthB.setToggleState (true, juce::dontSendNotification); panels(); resized(); };
        healthB.onClick = [this] { if (healthB.getToggleState()) { kitB.setToggleState (false, juce::dontSendNotification); healthView.refresh(); } else if (! compact()) kitB.setToggleState (true, juce::dontSendNotification); panels(); resized(); };
        removeB.onClick = [this]
        {   // the source of the selected file (metadata only and reversible: Restore source)
            const auto* d = rowAt (table.getSelectedRow());
            if (! d) { status.setText ("select a file of the source to remove", juce::dontSendNotification); return; }
            // B3-19 / B4-02: the index rows go on the model's own thread (bounded batches; close() joins it with its deadline)
            if (removeBusy) { status.setText ("still removing the previous source", juce::dontSendNotification); return; }
            juce::Component::SafePointer<MainView> safe (this);
            const bool started = model.startRemoveSource (d->rootId, [safe] (const fs::Status& st)
            {
                juce::MessageManager::callAsync ([safe, st]
                {
                    if (auto* v = safe.getComponent())
                    { v->removeBusy = false; v->report (st, "source removed: its user data is kept and nothing on disk was touched (Restore source undoes it)"); v->refresh(); v->requery(); }
                });
            });
            if (! started) { status.setText ("busy: indexing is running - remove the source when it is done", juce::dontSendNotification); return; }
            removeBusy = true; status.setText ("removing the source from the index ...", juce::dontSendNotification);
        };
        restoreB.onClick = [this] { for (auto& r : model.roots()) if (r.state == "removed") { report (model.restoreSource (r.id), "source restored - index it again"); break; } refresh(); };
        kitView.onStatus = [this] (const juce::String& s) { status.setText (s, juce::dontSendNotification); };
        healthView.onStatus = kitView.onStatus;
        kitView.planRows = [this] { std::string e; auto rows = model.discoverPage (filter, 0, 2000, &e); return rows; };
        kitView.deviceRate = [this] { auto* d = devices.getCurrentAudioDevice(); return d ? d->getCurrentSampleRate() : 0.0; };
        panels();
        table.setWantsKeyboardFocus (true);
        player.gain.store ((float) model.gainSetting());               // B3-08: validated (0..1), not the raw stored text
        if (withAudio)
        {
            const auto e = devices.initialiseWithDefaultDevices (0, 2);
            if (e.isEmpty()) devices.addAudioCallback (&out);
            else audioNote = "no audio device: " + e;
            // L0c C5: MIDI input plays the kit preview (every enabled input; notes only)
            for (auto& d : juce::MidiInput::getAvailableDevices()) devices.setMidiInputDeviceEnabled (d.identifier, true);
            devices.addMidiInputDeviceCallback ({}, &midiIn);
        }
        worker.setText (juce::String (model.workerStatus()) + (audioNote.isEmpty() ? juce::String() : "  |  " + audioNote), juce::dontSendNotification);
        refresh();
        requery();
        // N20 R22-06: what the owner must know after the start (e.g. a READ ONLY session on a full disk) is shown, and
        // stays in front of every later result line
        startNote = juce::String (model.startNote());
        if (startNote.isNotEmpty()) status.setText (startNote, juce::dontSendNotification);
        setSize (1500, 860);
        startTimerHz (10);
    }
    ~MainView() override { stopTimer(); likeCancel.store (true); if (likeJob.joinable()) likeJob.join(); devices.removeMidiInputDeviceCallback ({}, &midiIn); devices.removeAudioCallback (&out); player.stop(); model.cancelScan(); }
    // SLD-G2a-001: the UI's part of a quit, bounded by `ms`: audio stops, the Kit draft is saved first (G2S-04 / G2N-11),
    // then the background count, the "Like a file..." job and the Kit Builder job are cancelled and waited for.
    // "" = done; otherwise what is still running (nothing destroyed).
    std::string quiesce (int ms)
    {
        const auto t0 = juce::Time::getMillisecondCounterHiRes();
        auto left = [&] { return std::max (0, ms - (int) (juce::Time::getMillisecondCounterHiRes() - t0)); };
        stopTimer();
        devices.removeMidiInputDeviceCallback ({}, &midiIn); devices.removeAudioCallback (&out); player.stop();
        kitView.saveAtClose();
        likeCancel.store (true);
        if (! counter.quiesce (left())) return "background count still running";
        while (likeRunning.load() && left() > 0) std::this_thread::sleep_for (std::chrono::milliseconds (5));
        if (likeRunning.load()) return "similarity job still running";
        if (likeJob.joinable()) likeJob.join();
        return kitView.quiesce (left());
    }

    void showHealthForSnapshot() { healthView.refresh(); }
    void likeFileForSelftest (const juce::File& f) { likeFile (f); }   // SLD-G2a-001 quit scenario
    // L-P10 scripted keyboard flow (selftest): the Discover actions driven by keys only; returns "ok" or what failed
    std::string keyScript()
    {
        std::string out;
        auto expect = [&] (bool ok, const char* what) { if (! ok) out += std::string (out.empty() ? "" : "; ") + what; };
        if (total < 1) return "needs an indexed file";
        table.selectRow (0);
        const auto* d = rowAt (0); if (! d) return "no row";
        const auto row = *d;
        keyPressed (juce::KeyPress ('4', {}, '4'));
        expect (model.userData().db().scalarInt ("SELECT rating FROM item_user WHERE pcm_id = ?", { row.pcmId }).value_or (-1) == 4, "rating key");
        keyPressed (juce::KeyPress ('f', {}, 'f'));
        expect (model.userData().db().scalarInt ("SELECT favourite FROM item_user WHERE pcm_id = ?", { row.pcmId }).value_or (0) == 1, "favourite key");
        keyPressed (juce::KeyPress ('p', {}, 'p'));
        expect (model.userData().db().scalarInt ("SELECT protected FROM item_user WHERE pcm_id = ?", { row.pcmId }).value_or (0) == 1, "protect key");
        keyPressed (juce::KeyPress ('t', {}, 't'));
        expect (tagText.hasKeyboardFocus (true) || ! isShowing(), "tag focus key");
        table.selectRow (0);
        keyPressed (juce::KeyPress ('s', {}, 's'));
        expect (simMode || model.describe (0).remaining > 0 || ! status.getText().isEmpty(), "similar key");
        if (simMode) { keyPressed (juce::KeyPress (juce::KeyPress::backspaceKey)); expect (! simMode, "back key"); }
        keyPressed (juce::KeyPress (juce::KeyPress::escapeKey));
        // every interactive control has an accessible name (title or button text)
        for (auto* c : getChildren())
            if (c->isVisible() && c->getWantsKeyboardFocus() && c->getTitle().isEmpty() && dynamic_cast<juce::Button*> (c) == nullptr && dynamic_cast<juce::Label*> (c) == nullptr
                && dynamic_cast<KitView*> (c) == nullptr && dynamic_cast<HealthView*> (c) == nullptr)
                out += std::string (out.empty() ? "" : "; ") + "unnamed control";
        return out.empty() ? "ok" : out;
    }
    void refresh()
    {
        juce::String s = "Data folder: " + juce::String (model.dataDir()) + "\nRoots:\n";
        bool anySource = false;
        for (auto& r : model.roots()) { anySource |= r.kind == "source"; s << "  [" << r.kind << "] " << r.path << (r.state == "ok" ? juce::String() : "  (" + juce::String (r.state) + ")") << "\n"; }
        if (! anySource)
            s = "FIRST RUN - 1) Add source folder: your samples are only read, never changed. 2) Set assets folder (for kits you export). "
                "3) Add export folder. 4) Index sources. Everything the library keeps is in: " + juce::String (model.dataDir()) + "\n" + s;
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
        filter.showArchived = showArch.getToggleState();
        pages.clear(); simMode = false; ++simGen;                 // B4-07: a pending 'Like a file...' result no longer applies
        // SLD-G2a (N25): the first page now; the exact count in the background (never on this thread). A first page that
        // is not full IS the exact count. While counting: a NEW view offers its first page and says "counting"; the SAME
        // view again (after an edit, a scan, a move - G2N-01) keeps its previous number of rows, labelled as recounting,
        // so the selection and the scroll position are kept.
        const bool sameView = shownFilter && sameFilter (*shownFilter, filter) && shownTotal > 0;
        std::string pageError;
        auto first = model.discoverPage (filter, 0, 200, &pageError);
        shownFilter = filter;
        lastCountAt = juce::Time::getMillisecondCounter();
        if (! pageError.empty())
        {   // G2N-03: an error is never shown as "0 files"
            counter.cancel(); countGen = 0; total = 0; shownTotal = 0; countState = CountState::Failed; shownFilter.reset();
            count.setText ("query not run: " + juce::String (pageError), juce::dontSendNotification);
            table.updateContent(); table.repaint();
            return;
        }
        const bool complete = first.size() < 200;
        total = (std::int64_t) first.size();
        pages.emplace (0, std::move (first));
        if (complete) { counter.cancel(); countGen = 0; shownTotal = total; showCount (app::AppModel::ExactCount::Exact, total, {}); }
        else
        {
            countGen = counter.request (filter); countState = CountState::Counting;
            if (sameView && shownTotal >= total) { total = shownTotal; count.setText ("about " + juce::String (total) + " files (recounting...)", juce::dontSendNotification); }
            else count.setText (juce::String (total) + "+ files (counting...)", juce::dontSendNotification);
        }
        table.updateContent(); table.repaint();
    }
    static bool sameFilter (const app::AppModel::DiscoverFilter& a, const app::AppModel::DiscoverFilter& b)
    {
        return a.text == b.text && a.format == b.format && a.rootId == b.rootId && a.duplicatesOnly == b.duplicatesOnly && a.fact == b.fact
            && a.rule == b.rule && a.showArchived == b.showArchived;
    }
    // G2N-05 / G2N-02: an exact number is re-checked in the background every 2 s (a cache hit while nothing changed);
    // a failed count is retried the same way. Called from the view's timer.
    void recheckCount()
    {
        if (simMode || countGen != 0 || ! shownFilter || countState == CountState::Counting) return;
        const auto now = juce::Time::getMillisecondCounter();
        if (now - lastCountAt < 2000) return;
        lastCountAt = now;
        countGen = counter.request (*shownFilter); recheck = true;
    }
    void showCount (app::AppModel::ExactCount::State st, std::int64_t n, const std::string& error)
    {
        using S = app::AppModel::ExactCount;
        countState = st == S::Exact ? CountState::Exact : st == S::Stale ? CountState::Stale : CountState::Failed;
        if (st == S::Exact) count.setText (juce::String (n) + (n == 1 ? " file" : " files"), juce::dontSendNotification);
        else if (st == S::Stale) count.setText ("about " + juce::String (n) + " files (the library changed while counting)", juce::dontSendNotification);
        else count.setText (juce::String (total) + "+ files (count unavailable: " + juce::String (error) + "; retrying)", juce::dontSendNotification);
    }
    void countArrived (const app::AsyncCounter::Result& r)
    {   // message thread; a result for an older view (or after the view changed to similar results) is dropped
        if (r.gen != countGen || simMode) return;
        countGen = 0;
        const bool silent = recheck; recheck = false;
        lastCountAt = juce::Time::getMillisecondCounter();
        if (r.count.state == app::AppModel::ExactCount::Cancelled) { countState = CountState::Failed; return; }
        if (silent && r.count.state == app::AppModel::ExactCount::Exact && r.count.n == total && countState == CountState::Exact) return;   // unchanged
        if (r.count.state == app::AppModel::ExactCount::Exact || r.count.state == app::AppModel::ExactCount::Stale) { total = std::max<std::int64_t> (r.count.n, 0); shownTotal = total; }
        showCount (r.count.state, r.count.n, r.count.error);
        table.updateContent(); table.repaint();
    }

    // flow layout: rows wrap, so the window works from 640x360 logical (1280x720 at 200 %) upwards (L-P10)
    static void flow (juce::Rectangle<int>& area, std::initializer_list<std::pair<juce::Component*, int>> items, int h = 28, int gap = 4)
    {
        auto row = area.removeFromTop (h);
        for (auto [c, w] : items)
        {
            if (! c->isVisible()) continue;
            if (w > row.getWidth() && row.getWidth() < area.getWidth() + 1 && row.getX() > area.getX()) { area.removeFromTop (gap); row = area.removeFromTop (h); }
            c->setBounds (row.removeFromLeft (std::min (w, row.getWidth()))); row.removeFromLeft (gap);
        }
        area.removeFromTop (gap);
    }
    void resized() override
    {
        const bool c = compact();
        // compact (small window or 150/200 % DPI, L-P10): the less frequent controls move into the Menu button
        for (auto* x : std::initializer_list<juce::Component*> { &addSource, &setAssets, &addExport, &backup, &studioB, &reportB, &gainS, &rootsBox, &removeB, &restoreB,
                                                                 &collText, &collB, &thisFile, &showArch, &archB, &aspectBox, &sameFam, &likeB, &factBox, &sameAudio, &version, &worker })
            x->setVisible (! c);
        menuB.setVisible (c);
        panels();
        auto r = getLocalBounds().reduced (c ? 6 : 12);
        auto top = r.removeFromTop (24); title.setBounds (top.removeFromLeft (220)); version.setBounds (top); count.setBounds (c ? top : juce::Rectangle<int>());
        if (! c) { worker.setBounds (r.removeFromTop (18)); r.removeFromTop (4); }
        if (c)
        {
            flow (r, { { &menuB, 70 }, { &scan, 110 }, { &cancel, 120 }, { &discoverB, 86 }, { &kitB, 90 }, { &healthB, 76 } });
            flow (r, { { &search, 220 }, { &formatBox, 110 }, { &ratingBox, 80 }, { &favB, 84 }, { &protB, 76 } });
            flow (r, { { &tagText, 100 }, { &tagB, 44 }, { &simB, 100 }, { &backB, 56 } });
        }
        else
        {
            flow (r, { { &addSource, 150 }, { &setAssets, 150 }, { &addExport, 150 }, { &backup, 140 }, { &scan, 120 }, { &cancel, 130 }, { &studioB, 110 }, { &reportB, 120 }, { &gainS, 140 } });
            rootsBox.setBounds (r.removeFromTop (64)); r.removeFromTop (4);
            flow (r, { { &search, 320 }, { &formatBox, 110 }, { &factBox, 170 }, { &sameAudio, 130 }, { &count, 340 } });
            flow (r, { { &ratingBox, 80 }, { &favB, 84 }, { &archB, 80 }, { &protB, 80 }, { &tagText, 100 }, { &tagB, 44 }, { &collText, 100 }, { &collB, 44 }, { &thisFile, 120 }, { &showArch, 126 } });
            flow (r, { { &simB, 110 }, { &likeB, 110 }, { &backB, 60 }, { &aspectBox, 110 }, { &sameFam, 120 }, { &kitB, 100 }, { &healthB, 80 }, { &removeB, 120 }, { &restoreB, 120 } });
        }
        status.setBounds (r.removeFromBottom (22));
        r.removeFromBottom (4);
        if (c) { table.setBounds (r); kitView.setBounds (r); healthView.setBounds (r); return; }
        auto side = r.removeFromRight (std::min (440, r.getWidth() / 3)); r.removeFromRight (8);
        kitView.setBounds (side); healthView.setBounds (side);
        table.setBounds (r);
    }
    void showMenu()
    {   // compact mode: everything that is not on the three toolbar rows
        juce::PopupMenu m;
        m.addItem (1, "Add source folder..."); m.addItem (2, "Set assets folder..."); m.addItem (3, "Add export folder...");
        m.addItem (4, "Back up user data"); m.addItem (5, "Remove the selected file's source"); m.addItem (6, "Restore a removed source");
        m.addSeparator();
        m.addItem (7, "Archive selected"); m.addItem (8, "This file only (edits)", true, thisFile.getToggleState()); m.addItem (9, "Show archived", true, showArch.getToggleState());
        m.addItem (10, "Same audio only", true, sameAudio.getToggleState()); m.addItem (11, "Like a file..."); m.addItem (12, "Similar: same family", true, sameFam.getToggleState());
        m.addSeparator();
        m.addItem (13, "Studio mode", true, studioB.getToggleState()); m.addItem (14, "Report problem");
        juce::Component::SafePointer<MainView> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&menuB), [safe] (int id)
        {
            auto* v = safe.getComponent(); if (! v || id == 0) return;
            juce::Button* b[] = { nullptr, &v->addSource, &v->setAssets, &v->addExport, &v->backup, &v->removeB, &v->restoreB, &v->archB, &v->thisFile, &v->showArch,
                                  &v->sameAudio, &v->likeB, &v->sameFam, &v->studioB, &v->reportB };
            if (id >= 1 && id <= 14) b[id]->triggerClick();
        });
    }

    void paint (juce::Graphics& g) override { g.fillAll (juce::Colour (0xff1e2329)); }

    // L0d keyboard flow (L-P10): every Discover action without the mouse. Keys are ignored while a text field has focus.
    //   arrows: move + audition | space: play/stop | Esc: stop | 0-5: rating | F: favourite | P: protect | Shift+A: archive
    //   S: similar | Backspace: back to results | Ctrl+F: search | T: tag field | K: assign to the selected pad
    bool keyPressed (const juce::KeyPress& k) override
    {
        if (k == juce::KeyPress::spaceKey) { if (player.playing()) player.stop(); else auditionRow (table.getSelectedRow()); return true; }
        if (k == juce::KeyPress::escapeKey) { player.stop(); return true; }
        const auto c = k.getTextCharacter();
        if (k.getModifiers().isCommandDown() && (c == 'f' || c == 'F' || k.getKeyCode() == 'F')) { search.grabKeyboardFocus(); return true; }
        if (k.getModifiers().isCommandDown()) return false;
        if (c >= '0' && c <= '5') { editReport (model.setItemField (selectedRows(), app::AppModel::ItemField::Rating, c - '0')); return true; }
        if (c == 'f' || c == 'F') { favB.onClick(); return true; }
        if (c == 'p' || c == 'P') { protB.onClick(); return true; }
        if (c == 'A' && k.getModifiers().isShiftDown()) { archB.onClick(); return true; }
        if (c == 's' || c == 'S') { similarToSelected(); return true; }
        if (k == juce::KeyPress::backspaceKey && simMode) { backB.onClick(); return true; }
        if (c == 't' || c == 'T') { tagText.grabKeyboardFocus(); return true; }
        if (c == 'k' || c == 'K') { kitView.assignSelected(); return true; }
        return false;
    }

    // ---- TableListBoxModel: virtualised, pages of 200 rows fetched on demand
    int getNumRows() override { return simMode ? (int) simRows.size() : (int) std::min<std::int64_t> (total, 1 << 30); }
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
            case 6: if (simMode && row < (int) simWhy.size()) text = simWhy[(size_t) row]; break;
            default: break;
        }
        g.setColour (juce::Colours::white.withAlpha (0.9f)); g.setFont (14.0f);
        g.drawText (text, 4, 0, w - 8, h, juce::Justification::centredLeft, true);
    }
    void selectedRowsChanged (int row) override { auditionRow (row); kitView.setSelectedRow (rowAt (row)); }
    juce::String getCellTooltip (int row, int) override { const auto* d = rowAt (row); return d ? juce::String::fromUTF8 (d->rel.c_str()) : juce::String(); }

private:
    const app::AppModel::DiscoverRow* rowAt (int row)
    {
        if (simMode) return row >= 0 && row < (int) simRows.size() ? &simRows[(size_t) row] : nullptr;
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
        if (model.scanning()) return;
        std::vector<std::string> ids; for (auto& r : model.roots()) if (r.kind == "source" && r.state == "ok") ids.push_back (r.id);
        if (ids.empty()) { status.setText ("no source folder to index", juce::dontSendNotification); return; }
        for (auto* b : { &addSource, &setAssets, &addExport, &scan }) b->setEnabled (false);   // no root changes while scanning
        model.beginIndexing();
        cancel.setEnabled (true);
        juce::Component::SafePointer<MainView> safe (this);
        // L0c C1: the thread is the model's (it joins it at close); the summary comes back on the message thread
        // the progress text lives in a shared box: the view may close before the model has joined the scan thread
        model.startScan (ids, [box = progressBox] (const scan::Progress& p)
        {
            std::lock_guard<std::mutex> g (box->mu); box->text = juce::String (p.filesDone) + " files, " + juce::String (p.dirsDone) + " folders done";
        },
        [safe] (const std::string& summary)
        {
            juce::MessageManager::callAsync ([safe, summary]
            {
                if (auto* v = safe.getComponent())
                {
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
        recheckCount();                                          // SLD-G2a: background re-check of the shown count
        if (status.getText() != lastStatus) { lastStatus = status.getText(); messages.push_back (lastStatus.toStdString()); if (messages.size() > 200) messages.pop_front(); }
        if (model.scanning()) { std::lock_guard<std::mutex> g (progressBox->mu); status.setText ("indexing: " + progressBox->text, juce::dontSendNotification); return; }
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

    app::AppModel::SimilarQuery simQuery() const
    {
        app::AppModel::SimilarQuery q; q.k = 50; q.sameFamily = sameFam.getToggleState();
        switch (aspectBox.getSelectedId()) { case 2: q.envelope = 0.15f; q.pitch = 0.15f; break; case 3: q.timbre = 0.15f; q.pitch = 0.15f; break; case 4: q.timbre = 0.15f; q.envelope = 0.15f; break; default: break; }
        return q;
    }
    void similarToSelected()
    {
        const auto* d = rowAt (table.getSelectedRow());
        if (! d) { status.setText ("select a sound first", juce::dontSendNotification); return; }
        ++simGen;                                                   // B4-07 (B5-08: only when the view really changes)
        const auto ref = *d;
        simError.clear();
        showSimilar (model.similarTo (ref, simQuery(), &simError), "like " + juce::String::fromUTF8 (ref.rel.c_str()));
    }
    void showSimilar (std::vector<app::AppModel::SimilarHit> hits, const juce::String& what)
    {
        if (! simError.empty()) { status.setText ("similar: " + juce::String (simError), juce::dontSendNotification); simError.clear(); return; }
        simRows.clear(); simWhy.clear();
        for (auto& h : hits)
        {
            simRows.push_back (h.row);
            if (h.identical) { simWhy.push_back ("identical analysis (same sound, e.g. a copy or an inverted copy)"); continue; }   // B3-10
            simWhy.push_back ("timbre " + juce::String (juce::roundToInt (100 * h.share[0])) + "%  envelope " + juce::String (juce::roundToInt (100 * h.share[1]))
                              + "%  pitch " + juce::String (juce::roundToInt (100 * h.share[2])) + "%  (d " + juce::String (h.distance, 2) + ")");
        }
        simMode = true; counter.cancel(); countGen = 0; recheck = false;
        count.setText (juce::String ((int) simRows.size()) + " similar " + what, juce::dontSendNotification);
        table.updateContent(); table.deselectAllRows(); table.repaint();
        status.setText ("similar sounds: closest first; 'Why' shows each aspect's share of the difference. Backspace returns.", juce::dontSendNotification);
    }
    void saveGain() { std::string e; model.setSetting ("ui.gain", juce::String (juce::jlimit (0.0, 1.0, gainS.getValue()), 2).toStdString(), e); }
    void studio (bool on)
    {   // L-P13: the device is released on request (measured), and reopened when studio mode ends
        const auto t0 = juce::Time::getMillisecondCounterHiRes();
        if (on) { player.stop(); devices.closeAudioDevice(); status.setText ("studio mode: audio device released in " + juce::String (juce::Time::getMillisecondCounterHiRes() - t0, 1) + " ms", juce::dontSendNotification); }
        else { const auto e = devices.initialiseWithDefaultDevices (0, 2); status.setText (e.isEmpty() ? "studio mode off: audio device reopened" : "no audio device: " + e, juce::dontSendNotification); }
        std::string e; model.setSetting ("ui.studio", on ? "1" : "0", e);
    }
    // B3-05: the outside reference is analysed by a worker on a job thread (cancellable), never on the message thread
    void likeFile (const juce::File& f)
    {
        if (likeBusy) { status.setText ("similar: still analysing the previous file", juce::dontSendNotification); return; }
        if (likeJob.joinable()) likeJob.join();
        likeBusy = true; likeCancel.store (false);
        status.setText ("analysing " + f.getFileName() + " ...", juce::dontSendNotification);
        const auto path = u8 (f.getFullPathName()); const auto q = simQuery(); const auto name = f.getFileName();
        const int gen = ++simGen;
        juce::Component::SafePointer<MainView> safe (this);
        likeRunning.store (true);
        likeJob = std::thread ([this, safe, path, q, name, gen]
        {
            auto err = std::make_shared<std::string>();
            auto hits = std::make_shared<std::vector<app::AppModel::SimilarHit>> (model.similarToFile (path, q, err.get(), &likeCancel, 30000));
            likeRunning.store (false);
            juce::MessageManager::callAsync ([safe, hits, err, name, gen]
            {
                auto* v = safe.getComponent();
                if (v == nullptr) return;
                v->likeBusy = false;
                if (v->simGen != gen) { v->status.setText ("like " + name + ": result not shown (the view changed meanwhile)", juce::dontSendNotification); return; }   // B4-07
                v->simError = *err;
                v->showSimilar (std::move (*hits), "like " + name);
            });
        });
    }
    void chooseFile (const juce::String& what, std::function<void (const juce::File&)> then)
    {
        chooser = std::make_unique<juce::FileChooser> (what, juce::File(), "*.wav;*.wave;*.aif;*.aiff;*.flac", true);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                              [then] (const juce::FileChooser& fc) { if (fc.getResult() != juce::File()) then (fc.getResult()); });
    }
    app::AppModel::Scope scope() const { return thisFile.getToggleState() ? app::AppModel::Scope::Location : app::AppModel::Scope::Audio; }
    std::vector<app::AppModel::DiscoverRow> selectedRows()
    {
        std::vector<app::AppModel::DiscoverRow> v;
        const auto sel = table.getSelectedRows();
        for (int i = 0; i < sel.size() && v.size() < 10000; ++i) if (const auto* d = rowAt (sel[i])) v.push_back (*d);
        return v;
    }
    void editReport (const app::AppModel::EditReport& r)
    {   // every item has an outcome: nothing is skipped silently
        if (! r.error.empty()) { status.setText ("not changed: " + juce::String (r.error), juce::dontSendNotification); return; }
        std::map<std::string, int> why; for (auto& k : r.skipped) ++why[k.result];
        juce::String s = juce::String (r.ok) + " changed";
        for (auto& [k, n] : why) s << ", " << n << " skipped (" << k << ")";
        status.setText (s, juce::dontSendNotification);
        requery();
    }
    bool compact() const { return getWidth() < 1200; }
    void panels()
    {   // wide: Discover always, the side panel shows Kit Builder or Health. Compact (small window / high DPI): one at a time.
        const bool c = compact();
        if (c && ! wasCompact) { kitB.setToggleState (false, juce::dontSendNotification); healthB.setToggleState (false, juce::dontSendNotification); }
        if (! c && wasCompact && ! healthB.getToggleState()) kitB.setToggleState (true, juce::dontSendNotification);
        wasCompact = c;
        if (c && ! kitB.getToggleState() && ! healthB.getToggleState()) discoverB.setToggleState (true, juce::dontSendNotification);
        if (c && (kitB.getToggleState() || healthB.getToggleState())) discoverB.setToggleState (false, juce::dontSendNotification);
        discoverB.setVisible (c);
        kitView.setVisible (kitB.getToggleState() && ! (c && discoverB.getToggleState()));
        healthView.setVisible (healthB.getToggleState() && ! (c && discoverB.getToggleState()));
        table.setVisible (! c || discoverB.getToggleState());
    }

    app::AppModel& model;
    audition::Player player;
    kit::KitPreview preview;
    AuditionOut out;
    KitView kitView;
    HealthView healthView;
    juce::ComboBox ratingBox;
    juce::TextButton favB { "Favourite" }, archB { "Archive" }, protB { "Protect" }, tagB { "Tag" }, collB { "Add" }, kitB { "Kit Builder" }, healthB { "Health" },
                     removeB { "Remove source" }, restoreB { "Restore source" };
    juce::TextEditor tagText, collText;
    juce::ToggleButton thisFile, showArch, sameFam;
    juce::TextButton menuB { "Menu" };
    juce::TextButton simB { "Similar (S)" }, likeB { "Like a file..." }, backB { "Back" }, studioB { "Studio mode" }, reportB { "Report problem" }, discoverB { "Discover" };
    juce::ComboBox aspectBox; juce::Slider gainS;
    bool wasCompact = false;
    std::thread likeJob; std::atomic<bool> likeCancel { false }, likeRunning { false }; bool likeBusy = false; int simGen = 0;   // B3-05 / B4-07
    bool removeBusy = false;                                                             // B3-19 / B4-02
    bool simMode = false; std::vector<app::AppModel::DiscoverRow> simRows; std::vector<juce::String> simWhy; std::string simError;
    std::deque<std::string> messages; juce::String lastStatus;
    // MIDI input -> kit preview (any non-audio thread may produce notes)
    struct MidiIn : juce::MidiInputCallback
    {
        explicit MidiIn (kit::KitPreview& p) : preview (p) {}
        void handleIncomingMidiMessage (juce::MidiInput*, const juce::MidiMessage& m) override
        {
            if (! preview.deviceRunning()) return;                // B3-02: notes played while the DAW has the device are not queued
            if (m.isNoteOn()) preview.noteOn (m.getNoteNumber(), m.getVelocity());
            else if (m.isNoteOff()) preview.noteOff (m.getNoteNumber());
        }
        kit::KitPreview& preview;
    } midiIn { preview };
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
    juce::String scanSummary, startNote;
    int shownApplyRuns = 0;
    struct ProgressBox { std::mutex mu; juce::String text; };
    std::shared_ptr<ProgressBox> progressBox = std::make_shared<ProgressBox>();
    // SLD-G2a: the view's exact count, in the background. Declared LAST: destroyed (cancelled and joined) first, while
    // everything its callback could reach still exists; the callback only posts to the message thread.
    std::uint64_t countGen = 0;
    enum class CountState { Counting, Exact, Stale, Failed } countState = CountState::Failed;
    std::optional<app::AppModel::DiscoverFilter> shownFilter;      // the view whose count is shown
    std::int64_t shownTotal = 0;
    juce::uint32 lastCountAt = 0;
    bool recheck = false;
    juce::Component::SafePointer<MainView> self { this };
    app::AsyncCounter counter { model, [s = self] (const app::AsyncCounter::Result& r)
    {
        juce::MessageManager::callAsync ([s, r] { if (auto* v = s.getComponent()) v->countArrived (r); });
    } };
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
    std::string quiesce (int ms) { auto* v = dynamic_cast<MainView*> (getContentComponent()); return v == nullptr ? std::string() : v->quiesce (ms); }
};

// SLD-G2a-001: the whole quit under ONE deadline (the shell's 10 s hard limit). 1) every background activity is told to
// stop; 2) the UI's jobs are cancelled and waited for and the draft is saved (bounded); 3) the window goes; 4) the model
// closes on a helper thread, waited for with what is left. Nothing active is ever destroyed: if a step does not end in
// time the result says which, and the caller ends the process (equivalent to a kill: user data is covered by its
// commit-intent rules, the index is a cache).
// G2S-07: the stop signal (L-P12) and the quiescence are reported apart: signalMs = every background activity told to
// stop; quiescedMs = the UI's jobs ended and the draft saved; ms = the stores closed (the whole sequence)
struct QuitResult { bool complete = false; int ms = 0, signalMs = -1, quiescedMs = -1; std::string phase; };
QuitResult quitSequence (app::AppModel& model, const std::function<std::string (int)>& quiesceUi, const std::function<void()>& releaseUi, int hardMs)
{
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    auto elapsed = [&] { return (int) (juce::Time::getMillisecondCounterHiRes() - t0); };
    auto left = [&] { return std::max (0, hardMs - elapsed()); };
    QuitResult q;
    model.requestStop();
    q.signalMs = elapsed();
    if (quiesceUi)
        if (auto still = quiesceUi (left()); ! still.empty()) { q.ms = elapsed(); q.phase = still; return q; }
    q.quiescedMs = elapsed();
    if (releaseUi) releaseUi();
    auto done = std::make_shared<std::atomic<bool>> (false);
    std::thread closer ([&model, done, ms = left()] { (void) model.close (ms); done->store (true); });
    while (! done->load() && left() > 0) std::this_thread::sleep_for (std::chrono::milliseconds (5));
    if (! done->load()) { closer.detach(); q.ms = elapsed(); q.phase = "stores still closing (storage)"; return q; }
    closer.join();
    const auto o = model.lastClose();
    q.complete = o.complete; q.ms = elapsed(); q.phase = o.phase;
    return q;
}

// SLD-G2a-001 (G2S-07/08): the shell's quit sequence, measured in its own process and data folder (never the regular
// selftest's): a 300 000-row source removal (rows with real keys) runs on the model's thread and a "Like a file..."
// analysis on the UI's job thread when the quit starts. Printed: stop signal, quiescence and total times, whether the
// removal was still running at the quit and was interrupted by it, the phase. Exit 3 if the quit did not complete.
int selftestQuit (const juce::StringArray& args)
{
    juce::ScopedJuceInitialiser_GUI gui;
    app::AppModel m; std::string err;
    const auto exe = u8 (juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName());
    if (args.size() < 2 || ! m.open (args[0].toStdString(), exe, err)) { std::printf ("{\"quit\":null,\"error\":\"open\"}\n"); return 1; }
    if (! m.addSource (args[1].toStdString()).ok) { std::printf ("{\"quit\":null,\"error\":\"source\"}\n"); return 1; }
    std::string root; for (auto& r : m.roots()) if (r.kind == "source" && r.state == "ok") root = r.id;
    (void) m.scanSource (root); m.applyIndexEvents();
    std::string likePath;
    if (const auto first = m.discoverPage ({}, 0, 1); ! first.empty()) likePath = kit::absPathIn (m.registry(), first[0].rootId, first[0].rel);
    if (! m.index().db().run ("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 300000)"
                              " INSERT INTO files (root_id, rel_path, generation, state, content_hash, pcm_id, size, format)"
                              " SELECT ?, 'selftest-syn/' || x || '.wav', 1, 'present', lower (hex (randomblob (32))), lower (hex (randomblob (16))), 1000 + x, 'wav' FROM c", { root }).ok)
    { std::printf ("{\"quit\":null,\"error\":\"rows\"}\n"); return 1; }
    (void) m.index().db().exec ("PRAGMA wal_checkpoint(TRUNCATE)");
    auto view = std::make_unique<MainView> (m, false);
    std::atomic<long long> batches { 0 }; std::atomic<bool> interrupted { false }, finished { false };
    app::AppModel::testRemovalPhase = [&] (const char* p)
    {
        if (std::strcmp (p, "batch") == 0) ++batches;
        else if (std::strcmp (p, "rows_interrupted") == 0) interrupted = true;
        else if (std::strcmp (p, "rows") == 0) finished = true;
    };
    const bool started = m.startRemoveSource (root, {});
    for (int i = 0; started && i < 4000 && batches.load() < 3; ++i) std::this_thread::sleep_for (std::chrono::milliseconds (2));
    const long long atQuit = batches.load();
    if (! likePath.empty()) view->likeFileForSelftest (juce::File (juce::String::fromUTF8 (likePath.c_str())));
    const auto q = quitSequence (m, [&] (int ms) { return view->quiesce (ms); }, [&] { view.reset(); }, 9500);
    const bool stillRunningAtQuit = started && atQuit >= 3 && ! finished.load();
    std::printf ("{\"quit\":{\"ms\":%d,\"signal_ms\":%d,\"quiesced_ms\":%d,\"complete\":%s,\"phase\":\"%s\",\"removal_batches_before_quit\":%lld,"
                 "\"removal_running_at_quit\":%s,\"removal_interrupted_by_quit\":%s,\"removal_wal_peak_bytes\":%llu}}\n",
                 q.ms, q.signalMs, q.quiescedMs, q.complete ? "true" : "false", q.phase.c_str(), atQuit, stillRunningAtQuit ? "true" : "false",
                 interrupted.load() ? "true" : "false", (unsigned long long) m.removalWalPeak());
    std::fflush (stdout);
    if (! q.complete) std::_Exit (3);                           // something may still use the model: never destroy it
    app::AppModel::testRemovalPhase = nullptr;
    return 0;
}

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
    m.describe (1000);                                               // similarity analysis for the key script
    auto view = std::make_unique<MainView> (m, false);              // released by the quit sequence, before the model closes
    auto& v = *view;
    v.showHealthForSnapshot();
    const auto keys = v.keyScript();
    auto shot = [&] (const std::string& rel)
    {
        const auto img = v.createComponentSnapshot (v.getLocalBounds());
        juce::MemoryOutputStream png; juce::PNGImageFormat().writeImageToStream (img, png);
        return m.writer().createNew ("data", rel, std::vector<std::uint8_t> ((const std::uint8_t*) png.getData(), (const std::uint8_t*) png.getData() + png.getDataSize()));
    };
    const auto wr = shot ("selftest/main-view.png");
    // L-P10: 1280x720 at 150 % and 200 % = 853x480 and 640x360 logical pixels
    v.setSize (853, 480); (void) shot ("selftest/main-view-853x480.png");
    v.setSize (640, 360); (void) shot ("selftest/main-view-640x360.png");
    std::string be; const auto bk = m.backup (be);
    const auto workerStatus = m.workerStatus(); const int rootCount = (int) m.roots().size();   // read before the quit closes the model
    std::printf ("{\"ok\":true,\"source\":\"%s\",\"assets_inside_data_refused\":%s,\"screenshot\":%s,\"backup\":\"%s\",\"worker\":\"%s\",\"roots\":%d,\"indexed\":%lld,\"discover\":%lld,\"audition\":\"%s\",\"keys\":\"%s\"}\n",
                 srcResult.c_str(), assetsInData.ok ? "false" : "true", wr.status.ok ? "true" : "false", bk.c_str(), workerStatus.c_str(), rootCount,
                 (long long) indexed, (long long) listed, auditionResult.c_str(), keys.c_str());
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
    void shutdown() override
    {
        // SLD-G2a-001: one end-to-end 10 s limit (quitSequence). If it is not met, the reason is printed and the process
        // ends with code 3 - truthfully, never by destroying something still running
        // G2S-05: a watchdog holds the 10 s hard limit for every step on this thread too (UI teardown, the draft save on
        // slow storage); the sequence itself is bounded at 9.5 s and reports what it waited for
        std::atomic<bool> quitDone { false };
        std::thread watchdog ([&quitDone]
        {
            for (int i = 0; i < 1000 && ! quitDone.load(); ++i) std::this_thread::sleep_for (std::chrono::milliseconds (10));
            if (quitDone.load()) return;
            std::fprintf (stderr, "Sample Library Dudu: quit not complete within the 10 s hard limit (a step on the UI thread is "
                                  "waiting for storage); the process ends now. Acknowledged edits are kept (commit-intent rules); "
                                  "the index is rebuilt where needed.\n");
            std::fflush (stderr);
            std::_Exit (3);
        });
        const auto q = quitSequence (model, [this] (int ms) { return window ? window->quiesce (ms) : std::string(); }, [this] { window.reset(); }, 9500);
        quitDone.store (true);
        watchdog.join();
        if (! q.complete)
        {
            std::fprintf (stderr, "Sample Library Dudu: quit not complete within 10 s (%s, %d ms); the process ends now. "
                                  "Acknowledged edits are kept (commit-intent rules); the index is rebuilt where needed.\n", q.phase.c_str(), q.ms);
            std::fflush (stderr);
            std::_Exit (3);
        }
    }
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
    if (argc >= 3 && (std::string (argv[1]) == "--selftest" || std::string (argv[1]) == "--selftest-quit"))
    {
        juce::StringArray a; for (int i = 2; i < argc; ++i) a.add (juce::String::fromUTF8 (argv[i]));
        return std::string (argv[1]) == "--selftest" ? selftest (a) : selftestQuit (a);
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
    if (n >= 3 && (store[1] == "--selftest" || store[1] == "--selftest-quit"))
    {
        if (GetStdHandle (STD_OUTPUT_HANDLE) == nullptr && AttachConsole (ATTACH_PARENT_PROCESS)) { FILE* f = nullptr; freopen_s (&f, "CONOUT$", "w", stdout); }
        juce::StringArray a; for (int i = 2; i < n; ++i) a.add (juce::String::fromUTF8 (store[(size_t) i].c_str()));
        return store[1] == "--selftest" ? selftest (a) : selftestQuit (a);
    }
    juce::JUCEApplicationBase::createInstance = &createApp;
    return juce::JUCEApplicationBase::main();
}
#else
int main (int argc, char** argv) { return entry (argc, argv); }
#endif
