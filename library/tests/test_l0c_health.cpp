// L0c C7 Health (design D1 C7): a read-only overview with exact totals and bounded lists, plain advice, and the one
// explicit owner action of resolving a re-attach offer. Synthetic store rows only.
#include "T.h"
#include "AppModel.h"
#include "store/Stores.h"
#include <filesystem>
#include <string>

namespace fsys = std::filesystem;
using namespace sld;
namespace
{
const std::string kExe = SLD_TEST_WORKER_EXE;
std::string s8 (const fsys::path& p) { auto u = p.u8string(); return std::string (u.begin(), u.end()); }
}

TEST (L0cHealth, TheOverviewIsReadOnlyBoundedAndSaysWhatToDo)
{
    const fsys::path base (sldt::tempDir ("l0c-health"));
    fsys::create_directories (base / "Samples");
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), kExe, err));
    CHECK (m.addSource (s8 (base / "Samples")).ok);
    std::string src; for (auto& r : m.roots()) if (r.kind == "source") src = r.id;
    {
        fs::RootRegistry reg; reg.add ("data", s8 (base / "Data"), fs::RootKind::Data);
        store::Index ix; CHECK (ix.open (reg, "data").ok);
        for (int i = 0; i < 4; ++i)
            ix.db().run ("INSERT INTO files (root_id, rel_path, dir_rel, size, content_hash, pcm_id, generation, state, format, born_gen, facts_flags) VALUES (?,?,'',1,?,?,1,?,'wav',1,?)",
                         { src, "f" + std::to_string (i) + ".wav", "c" + std::to_string (i), i < 3 ? std::string ("pA") : std::string ("pB"), i == 3 ? std::string ("missing") : std::string ("present"), (std::int64_t) (i == 0 ? 1 : 0) });
        ix.db().run ("INSERT INTO dup_pcm VALUES ('pA')", {});
        for (int i = 0; i < 600; ++i)
            ix.db().run ("INSERT INTO quarantine (fs_volume, fs_id_hi, fs_id_lo, size, mtime_ns, location, op, reason, at) VALUES (1, 0, ?, 1, 1, 'x', 'identify', 'crash', ?)", { (std::int64_t) i, (std::int64_t) i });
        ix.db().run ("INSERT INTO container_facts (content_hash, format, json, facts_version) VALUES ('c0', 'wav', '{}', 1)", {});
        ix.db().close();
    }
    CHECK (m.userData().db().run ("INSERT INTO reattach_offers (location, reason, old_content_hash, old_pcm_id, payload, created_at) VALUES (?, 'replaced', 'c9', 'p9', '{}', 1)", { src + ":f9.wav" }).ok);
    CHECK (m.userData().db().run ("INSERT INTO invalid_publications (root_id, rel, abs_path, reason, at) VALUES ('exp', 'Kit.dudukitz', '/x/Kit.dudukitz', 'verify_failed', 1)", {}).ok);
    const auto udBefore = m.userData().db().totalChanges();
    const auto h = m.health();
    CHECK (h.error.empty());
    CHECK (m.userData().db().totalChanges() == udBefore);                     // read-only
    CHECK (h.quarantineTotal == 600); CHECK ((int) h.quarantine.size() == app::AppModel::kHealthListCap);
    CHECK (h.offersTotal == 1 && h.offers.size() == 1); CHECK (h.invalidTotal == 1 && h.invalidPublications[0].absPath == "/x/Kit.dudukitz");
    CHECK (h.duplicateAudio == 1); CHECK (h.duplicateFiles == 3);
    CHECK (h.facts.at ("digital_silence") == 1); CHECK (h.factsToUpgrade == 1);
    std::int64_t missing = -1; for (auto& r : h.roots) if (r.id == src) missing = r.missing;
    CHECK (missing == 1);
    for (auto& a : h.advice) sldt::note ("advice", a);
    CHECK (h.advice.size() >= 6);                                              // missing, quarantine, offers, invalid, facts, no backup
    // the explicit owner action: dismissing an offer (accepting is the reviewed reattach path, N20)
    CHECK (m.resolveOffer (h.offers[0].id, false).ok);
    CHECK (m.health().offersTotal == 0);
    CHECK (m.close());
    CHECK (m.health().error == "closed");
}
