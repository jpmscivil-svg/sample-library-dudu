// L0c C1 (D2 4.1; design review B1-03): a Db must not close while a section that released the connection to sync a
// file or write the commit-intent record is still running, and nothing of an old session may write into a new one.
// Synthetic data only.
#include "T.h"
#include "store/Db.h"
#include "fs/SafeWriter.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace fsys = std::filesystem;
using namespace sld;
using clk = std::chrono::steady_clock;

namespace
{
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
std::string slurp (const fsys::path& p) { std::ifstream in (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (in)), {}); }
struct HookGuard { ~HookGuard() { store::Db::testUnlockedHook = nullptr; } };

struct Store
{
    fsys::path base; fs::RootRegistry reg;
    explicit Store (const char* tag)
    {
        base = fsys::path (sldt::tempDir (tag));
        std::error_code ec; fsys::create_directories (base / "Data", ec);
        reg.add ("data", s8 (base / "Data"), fs::RootKind::Data);
    }
    bool open (store::Db& d, bool create)
    {
        if (! d.open (reg, "data", "s.sqlite").ok) return false;
        if (! d.enableCommitIntent().ok) return false;
        if (create && ! d.exec ("CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY, b BLOB)").ok) return false;
        return true;
    }
    ~Store() { std::error_code ec; fsys::remove_all (base, ec); }
};
bool deferredBatch (store::Db& d, int rows)
{
    store::Db::Tx tx (d, store::Db::Tx::Sync::Deferred);
    if (! tx.active()) return false;
    for (int k = 0; k < rows; ++k) if (! d.run ("INSERT INTO t (b) VALUES (randomblob (?))", { (std::int64_t) 2000 }).ok) return false;
    return tx.commit().ok;
}
} // namespace

// T-LIFE-1: close while the WAL sync of a deferred batch runs WITHOUT the connection, stalled for 1.5 s
TEST (L0cLife, CloseWaitsForAnUnlockedSyncAndTheStoreReopensIntact)
{
    HookGuard hg; Store st ("l0c-life1");
    std::int64_t rows = 0;
    {
        store::Db d; CHECK (st.open (d, true));
        for (int i = 0; i < 3; ++i) { CHECK (deferredBatch (d, 3)); CHECK (d.syncDeferred().ok); }
        CHECK (deferredBatch (d, 3));                                        // this one's WAL sync is still pending
        std::atomic<bool> inSync { false };
        store::Db::testUnlockedHook = [&] (const char* site) { if (std::string (site) == "syncDeferred.wal") { inSync = true; std::this_thread::sleep_for (std::chrono::milliseconds (1500)); } };
        std::thread bg ([&] { d.syncDeferred(); });
        while (! inSync) std::this_thread::sleep_for (std::chrono::milliseconds (5));
        const auto t0 = clk::now();
        d.close();                                                           // must wait for the unlocked sync
        const double ms = std::chrono::duration<double, std::milli> (clk::now() - t0).count();
        bg.join();
        store::Db::testUnlockedHook = nullptr;
        sldt::note ("close_waited_ms", std::to_string ((int) ms));
        CHECK (ms >= 1000);
    }
    {
        store::Db d; CHECK (st.open (d, false));
        rows = d.scalarInt ("SELECT count(*) FROM t").value_or (-1);
        std::vector<store::Row> r; CHECK (d.query ("PRAGMA integrity_check", {}, r).ok);
        CHECK (r.size() == 1 && std::get<std::string> (r[0][0]) == "ok");
    }
    CHECK (rows == 12);
}

// T-LIFE-1b: close (and reopen) while the record for the next commit is being written WITHOUT the connection: the old
// session's write finishes before close returns, and nothing of it reaches the new session's record
TEST (L0cLife, AStalledRecordWriteNeverReachesTheReopenedSession)
{
    HookGuard hg; Store st ("l0c-life1b");
    store::Db d; CHECK (st.open (d, true));
    CHECK (deferredBatch (d, 2)); CHECK (d.syncDeferred().ok);
    std::atomic<bool> inWrite { false }, release { false };
    store::Db::testUnlockedHook = [&] (const char* site) { if (std::string (site) == "prearmRecord") { inWrite = true; const auto t = clk::now(); while (! release && clk::now() - t < std::chrono::seconds (3)) std::this_thread::sleep_for (std::chrono::milliseconds (5)); } };
    std::thread bg ([&] { d.prearm(); });
    while (! inWrite) std::this_thread::sleep_for (std::chrono::milliseconds (5));
    std::atomic<bool> closed { false };
    std::thread closer ([&] { d.close(); closed = true; });
    std::this_thread::sleep_for (std::chrono::milliseconds (300));
    CHECK (! closed.load());                                                 // close is waiting for the record write
    release = true;
    closer.join();
    store::Db::testUnlockedHook = nullptr;
    CHECK (st.open (d, false));                                              // the new session
    CHECK (d.exec ("INSERT INTO t (b) VALUES (x'01')").ok);                  // writes (and clears) its own record
    const std::string rec = slurp (st.base / "Data" / "s.sqlite-intent");
    bg.join();                                                               // the old session's prearm ends after this
    CHECK (slurp (st.base / "Data" / "s.sqlite-intent") == rec);
    CHECK (d.scalarInt ("SELECT count(*) FROM t").value_or (-1) == 3);
    d.close();
}

// a section that would start after close began is refused (it never runs against a closing connection)
TEST (L0cLife, NoUnlockedSectionStartsWhileClosing)
{
    HookGuard hg; Store st ("l0c-life-gate");
    store::Db d; CHECK (st.open (d, true));
    CHECK (deferredBatch (d, 1));
    std::atomic<int> entered { 0 };
    store::Db::testUnlockedHook = [&] (const char*) { ++entered; };
    d.close();
    CHECK (! d.syncDeferred().ok || entered.load() == 0);                    // closed: nothing pending, nothing entered
    CHECK (entered.load() == 0);
    store::Db::testUnlockedHook = nullptr;
}
