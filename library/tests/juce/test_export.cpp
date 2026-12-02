// WP5: assets root, validator, exports and T-ASSET-1 on synthetic sources (N01 §6; G0-ter correction: T-ASSET-1
// deletes the app folder, the data root, all caches AND the external assets root for self-contained exports).
#include "T.h"
#include "JuceUtil.h"
#include "kit/Export.h"
#include "sd/Presets.h"
#include "sd/Render.h"
#include "sd/Sha256.h"
#include <filesystem>
#include <fstream>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }

std::string treeDigest (const fsys::path& root)
{
    std::string s;
    std::vector<fsys::path> files;
    for (auto& e : fsys::recursive_directory_iterator (root)) files.push_back (e.path());
    std::sort (files.begin(), files.end());
    for (auto& p : files)
    {
        s += s8 (fsys::relative (p, root)) + "|";
        if (fsys::is_regular_file (p)) s += sd::fileSha256 (jf (p)).toStdString();
        s += "\n";
    }
    return s;
}

struct World
{
    fsys::path base, app, src, data, assets, exp1, exp2, vstCache;
    fs::RootRegistry reg;
    std::unique_ptr<fs::SafeWriter> w;
    std::unique_ptr<worker::WorkerPool> pool;
    explicit World (const std::string& tag)
    {
        base = sldt::tempDir (tag);
        app = base / "App"; src = base / "Samples"; data = base / "AppData"; assets = base / "Documents" / "Sample Library Dudu Assets";
        exp1 = base / "Exports"; exp2 = base / "Moved"; vstCache = base / "VstCache";
        for (auto& d : { app, src, data, assets, exp1, exp2, vstCache }) fsys::create_directories (d);
        // the "app folder": the product exe runs from here and is deleted later
        const fsys::path exe (SLD_PRODUCT_EXE);
        fsys::copy_file (exe, app / exe.filename());
        CHECK (reg.add ("src", s8 (src), fs::RootKind::Source).ok);
        CHECK (reg.add ("data", s8 (data), fs::RootKind::Data).ok);
        CHECK (reg.add ("assets", s8 (assets), fs::RootKind::Assets).ok);
        CHECK (reg.add ("exp1", s8 (exp1), fs::RootKind::Export).ok);
        CHECK (reg.add ("exp2", s8 (exp2), fs::RootKind::Export).ok);
        w = std::make_unique<fs::SafeWriter> (reg);
        pool = std::make_unique<worker::WorkerPool> (s8 (app / exe.filename()), w.get(), "data");
    }
};

// fills fileHash + pcmDigest of every layer from a scan worker (the UI process never decodes)
bool identifyKit (World& W, sd::Kit& k)
{
    for (auto& pad : k.pads)
        if (pad.used)
            for (auto& l : pad.layers)
            {
                const auto id = kit::identify (*W.pool, W.reg, l.sample.absPath.toStdString(), true);
                if (! id.ok) { sldt::note ("identify_failed", l.sample.absPath.toStdString() + " " + id.error); return false; }
                l.sample.fileHash = id.contentHash; l.sample.pcmDigest = id.pcmId;
            }
    return true;
}

sldj::RenderSpec spec (int pads)
{
    sldj::RenderSpec s; s.rate = 48000; s.block = 256; s.frames = 48000;
    for (int p = 0; p < pads; ++p) { s.events.push_back ({ 37 + 911 * p, 36 + p, 100 - 3 * p }); s.events.push_back ({ 24000 + 333 * p, 36 + p, 60 + p }); }
    return s;
}

struct Built { sd::Kit kit; int ordinary = 0, rendered = 0, monolithDerived = 0; };

// ordinary sources (WAV 16/24/float, AIFF, FLAC), a rendered asset and a monolith-derived (materialised) asset
Built buildKit (World& W)
{
    Built b;
    const double r = 48000;
    sldj::writeAudio (jf (W.src / "Kicks" / "kick.wav"), { sldj::noise (9000, 1, 0.8f, 0.08, r) }, r, 24);
    sldj::writeAudio (jf (W.src / "Snares" / "snare.wav"), { sldj::noise (12000, 2), sldj::noise (12000, 3) }, 44100, 16);
    sldj::writeAudio (jf (W.src / "Hats" / "hat.aif"), { sldj::noise (4000, 4, 0.4f, 0.03, r) }, r, 24, "aiff");
    sldj::writeAudio (jf (W.src / "Tones" / "tone.flac"), { sldj::sine (20000, 220.0, 96000), sldj::sine (20000, 330.0, 96000) }, 96000, 16, "flac");
    sldj::writeAudio (jf (W.src / "Fx" / "float.wav"), { sldj::noise (7000, 5, 0.3f, 0.2, r) }, r, 32);
    sd::Kit k = sd::Kit::makeDefault(); k.name = "Asset Test Kit";
    for (auto& p : k.pads) { p.used = false; p.layers.clear(); }
    auto pad = [&] (int i, const fsys::path& f, int out)
    {
        auto& p = k.pads[(size_t) i]; p.used = true; p.name = "P" + juce::String (i + 1); p.notes = { { 36 + i, 0 } }; p.output = out;
        sd::Layer l; l.sample.absPath = jf (f).getFullPathName(); p.layers = { l };
    };
    pad (0, W.src / "Kicks" / "kick.wav", 0); pad (1, W.src / "Snares" / "snare.wav", 1); pad (2, W.src / "Hats" / "hat.aif", 2);
    pad (3, W.src / "Tones" / "tone.flac", 3); pad (4, W.src / "Fx" / "float.wav", 0);
    k.pads[1].filter = { sd::FilterType::LowPass, 3000.0, 0.25 }; k.pads[3].tuneSemis = -5; k.pads[4].levelDb = -6.0;
    b.ordinary = 5;
    CHECK (identifyKit (W, k));

    // rendered asset: pad 1 rendered by the core engine, stored in the assets root
    {
        std::vector<std::vector<std::shared_ptr<const sd::SampleData>>> smp ((size_t) sd::kMaxPads);
        smp[0].push_back (sd::decodeSample (juce::File (k.pads[0].layers[0].sample.absPath)).data);
        std::vector<float> L, R; sd::RenderPadOptions o; o.sampleRate = r;
        CHECK (sd::renderPad (k, 0, smp, o, L, R).ok);
        kit::AssetStore as (W.reg, *W.w, "assets"); kit::AssetRef ar;
        CHECK (as.put (sldj::wavBytes (L, R, r, 24), "rendered", ".wav", ar).ok);
        kit::AssetRef again; CHECK (as.put (sldj::wavBytes (L, R, r, 24), "rendered", ".wav", again).ok); CHECK (again.reused);
        auto& p = k.pads[5]; p.used = true; p.name = "Rendered"; p.notes = { { 41, 0 } }; p.output = 4;
        sd::Layer l; l.sample.absPath = juce::String::fromUTF8 (ar.absPath.c_str()); p.layers = { l };
        b.rendered = 1;
    }
    // monolith-derived: a portable kit found in the sources is opened into the data-root cache (temporary) and its
    // sample is MATERIALISED into the durable assets root (the cache copy is never referenced)
    {
        sldj::writeAudio (jf (W.base / "setup" / "boom.wav"), { sldj::noise (15000, 9, 0.7f, 0.3, r) }, r, 24);
        sd::Kit mk = sd::Kit::makeDefault(); mk.name = "Found";
        for (auto& p : mk.pads) { p.used = false; p.layers.clear(); }
        mk.pads[0].used = true; sd::Layer l; l.sample.absPath = jf (W.base / "setup" / "boom.wav").getFullPathName(); mk.pads[0].layers = { l };
        juce::String err; CHECK (sd::writeMonolith (mk, jf (W.src / "Found.dudukitz"), err));
        fsys::create_directories (W.data / "cache" / "monolith");
        sd::Kit opened; sd::LoadReport lr;
        CHECK (sd::openMonolith (jf (W.src / "Found.dudukitz"), jf (W.data / "cache" / "monolith"), opened, lr));
        const auto extracted = opened.pads[0].layers[0].sample;
        const auto id = kit::identify (*W.pool, W.reg, extracted.absPath.toStdString(), true);
        CHECK (id.ok);
        kit::AssetStore as (W.reg, *W.w, "assets"); kit::AssetRef ar;
        CHECK (as.putFile (extracted.absPath.toStdString(), id.contentHash, "materialised", ".wav", ar).ok);
        auto& p = k.pads[6]; p.used = true; p.name = "From archive"; p.notes = { { 42, 0 } }; p.output = 16;
        sd::Layer ml; ml.sample.absPath = juce::String::fromUTF8 (ar.absPath.c_str());
        ml.sample.originArchive = jf (W.src / "Found.dudukitz").getFullPathName(); ml.sample.originEntry = extracted.originEntry;
        p.layers = { ml };
        b.monolithDerived = 1;
    }
    CHECK (identifyKit (W, k));
    b.kit = k;
    return b;
}

void deleteVolatile (World& W, bool alsoAssets)
{
    W.pool.reset();                                     // no worker survives (they ran from the app folder)
    fsys::remove_all (W.app);                           // the app folder
    fsys::remove_all (W.data);                          // the data root: stores, caches, scratch
    if (alsoAssets) fsys::remove_all (W.assets);        // the external assets root
}

struct Ref { sldj::Outputs core, vst; };
Ref renderRef (const sd::Kit& k)
{
    Ref r; std::string e;
    CHECK (sldj::renderCore (k, spec (8), r.core, e)); if (! e.empty()) sldt::note ("ref_core_error", e);
#if SLD_VST3_HOST
    CHECK (sldj::renderVst (k, spec (8), r.vst, e)); if (! e.empty()) sldt::note ("ref_vst_error", e);
#endif
    return r;
}

void expectSame (const Ref& ref, const sd::Kit& after, const std::string& label)
{
    std::string e; sldj::Outputs b;
    CHECK (sldj::renderCore (after, spec (8), b, e));
    if (! e.empty()) { sldt::note (label + "_error", e); return; }
    const auto c = sldj::compare (ref.core, b);
    sldt::note (label + "_core_peak_err_db", std::to_string (c.peakDb));
    CHECK (c.within (-120.0)); CHECK (c.refPeakDb > -40.0);
#if SLD_VST3_HOST
    sldj::Outputs vb;
    CHECK (sldj::renderVst (after, spec (8), vb, e));
    if (! e.empty()) { sldt::note (label + "_vst_error", e); return; }
    const auto v = sldj::compare (ref.vst, vb);
    sldt::note (label + "_vst_peak_err_db", std::to_string (v.peakDb));
    CHECK (v.within (-120.0)); CHECK (v.refPeakDb > -40.0);
#endif
}
} // namespace

TEST (Export, ValidatorRules)
{
    World W ("x-validator");
    auto B = buildKit (W);
    kit::Validator v (W.reg, *W.pool);
    auto ok = v.validateKit (B.kit);
    CHECK (ok.ok); CHECK_EQ (ok.checked, 7);
    for (auto& i : ok.issues) sldt::note ("unexpected", i.where + " " + i.code + " " + i.detail);
    // a sample in the data-root cache, in a temp folder outside every root, missing, changed, or with the wrong PcmId
    auto bad = B.kit;
    sldj::writeAudio (jf (W.data / "cache" / "c.wav"), { sldj::noise (100, 7) }, 48000, 16);
    sldj::writeAudio (jf (W.base / "Temp" / "t.wav"), { sldj::noise (100, 8) }, 48000, 16);
    bad.pads[0].layers[0].sample.absPath = jf (W.data / "cache" / "c.wav").getFullPathName();
    bad.pads[1].layers[0].sample.absPath = jf (W.base / "Temp" / "t.wav").getFullPathName();
    bad.pads[2].layers[0].sample.absPath = jf (W.src / "nope.wav").getFullPathName();
    bad.pads[3].layers[0].sample.fileHash = juce::String::repeatedString ("0", 64);
    bad.pads[4].layers[0].sample.pcmDigest = bad.pads[0].layers[0].sample.pcmDigest;   // claims another sample's audio
    bad.pads[5].layers[0].sample.fileHash = {};
    auto r = v.validateKit (bad);
    CHECK (! r.ok);
    std::map<std::string, std::string> codes; for (auto& i : r.issues) codes[i.where] = i.code;
    CHECK_EQ (codes["pad 1 layer 1"], std::string ("inside_data_root"));
    CHECK_EQ (codes["pad 2 layer 1"], std::string ("outside_library_roots"));
    CHECK_EQ (codes["pad 3 layer 1"], std::string ("missing"));
    CHECK_EQ (codes["pad 4 layer 1"], std::string ("content_hash_mismatch"));
    CHECK_EQ (codes["pad 5 layer 1"], std::string ("pcm_id_mismatch"));
    CHECK_EQ (codes["pad 6 layer 1"], std::string ("no_recorded_hash"));
    // a link into a source root is refused (never followed)
    std::error_code ec; fsys::create_symlink (W.src / "Kicks" / "kick.wav", W.base / "Temp" / "link.wav", ec);
    if (! ec)
    {
        auto l = B.kit; l.pads[0].layers[0].sample.absPath = jf (W.base / "Temp" / "link.wav").getFullPathName();
        auto lr = v.validateKit (l); CHECK (! lr.ok); CHECK_EQ (lr.issues[0].code, std::string ("reparse_point"));
    }
    // a referenced export is refused when validation fails, and nothing is written
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    auto er = x.referencedKit (bad, "exp1", "bad/Bad.dudukit");
    CHECK (! er.ok); CHECK (! fsys::exists (W.exp1 / "bad" / "Bad.dudukit"));
}

TEST (Export, AssetStoreNeverReplaces)
{
    World W ("x-assets");
    kit::AssetStore as (W.reg, *W.w, "assets");
    const std::vector<std::uint8_t> a { 1, 2, 3 }, b { 4, 5, 6 };
    kit::AssetRef ra, rb;
    CHECK (as.put (a, "rendered", ".bin", ra).ok); CHECK (! ra.reused);
    // plant different bytes at b's content address: the store must refuse, not overwrite
    const auto hb = fs::sha256Hex (b);
    fsys::create_directories (W.assets / "rendered" / hb.substr (0, 2));
    std::ofstream (W.assets / "rendered" / hb.substr (0, 2) / (hb + ".bin"), std::ios::binary) << "tampered";
    const auto st = as.put (b, "rendered", ".bin", rb);
    CHECK (! st.ok); CHECK_EQ (st.error, std::string ("asset_collision"));
    std::ifstream f (W.assets / "rendered" / hb.substr (0, 2) / (hb + ".bin")); std::string got; f >> got; CHECK_EQ (got, std::string ("tampered"));
    // the assets root cannot be the data root or inside it
    fs::RootRegistry r2; CHECK (r2.add ("data", s8 (W.data), fs::RootKind::Data).ok);
    fs::SafeWriter w2 (r2); kit::AssetStore wrong (r2, w2, "data");
    CHECK_EQ (wrong.put (a, "rendered", ".bin", ra).error, std::string ("not_an_assets_root"));
}

TEST (Export, TAsset1_ReferencedKit)
{
    World W ("x-ref");
    auto B = buildKit (W);
    const auto srcBefore = treeDigest (W.src);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    auto r = x.referencedKit (B.kit, "exp1", "Referenced/Asset Test Kit.dudukit");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail);
    CHECK (r.ok); CHECK_EQ (r.dependsOn, 7); CHECK (! r.selfContained);
    const auto ref = renderRef (B.kit);
    CHECK (! x.referencedKit (B.kit, "exp1", "Referenced/Asset Test Kit.dudukit").ok);       // never overwrites
    deleteVolatile (W, false);                                                                // assets root is durable
    sd::LoadReport lr; auto k2 = sd::kitFromJson (jf (r.mainAbs).loadFileAsString(), lr);
    std::string err; CHECK (sldj::resolveAll (k2, jf (r.mainAbs).getParentDirectory(), err)); sldt::note ("resolve", err);
    expectSame (ref, k2, "referenced");
    CHECK_EQ (treeDigest (W.src), srcBefore);
    // without the assets root the referenced export fails VALIDATION (it does not silently play something else)
    fsys::remove_all (W.assets);
    auto k3 = sd::kitFromJson (jf (r.mainAbs).loadFileAsString(), lr);
    std::string err3; CHECK (! sldj::resolveAll (k3, jf (r.mainAbs).getParentDirectory(), err3));
    fs::RootRegistry reg2; CHECK (reg2.add ("src", s8 (W.src), fs::RootKind::Source).ok);
    fsys::create_directories (W.base / "AppData2");
    CHECK (reg2.add ("data", s8 (W.base / "AppData2"), fs::RootKind::Data).ok);
    const fsys::path exe (SLD_PRODUCT_EXE);
    worker::WorkerPool pool2 (exe.string());
    kit::Validator v2 (reg2, pool2);
    auto vr = v2.validateKit (k3);
    CHECK (! vr.ok);
    int missing = 0; for (auto& i : vr.issues) missing += i.code == "missing";
    CHECK_EQ (missing, 2);                                                                    // the rendered + materialised assets
}

TEST (Export, TAsset1_CollectedFolderIsSelfContained)
{
    World W ("x-collected");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    auto r = x.collected (B.kit, "exp1", "Asset Test Kit");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail);
    CHECK (r.ok); CHECK_EQ (r.copied, 7); CHECK (r.selfContained);
    const auto ref = renderRef (B.kit);
    CHECK (! x.collected (B.kit, "exp1", "Asset Test Kit").ok);                              // never overwrites
    deleteVolatile (W, true);                                                                 // app + data + caches + assets
    fsys::rename (W.exp1 / "Asset Test Kit", W.exp2 / "Moved Kit");                           // and the export moves
    const auto moved = W.exp2 / "Moved Kit" / "Asset Test Kit.dudukit";
    sd::LoadReport lr; auto k2 = sd::kitFromJson (jf (moved).loadFileAsString(), lr);
    std::string err; CHECK (sldj::resolveAll (k2, jf (moved).getParentDirectory(), err)); sldt::note ("resolve", err);
    for (auto& p : k2.pads) for (auto& l : p.layers) CHECK (l.sample.absPath.startsWith (jf (W.exp2).getFullPathName()));
    expectSame (ref, k2, "collected");
}

TEST (Export, TAsset1_PortableArchiveIsSelfContained)
{
    World W ("x-dudukitz");
    auto B = buildKit (W);
    const auto ref = renderRef (B.kit);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    auto r = x.monolith (B.kit, "exp1", "Asset Test Kit.dudukitz");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail);
    CHECK (r.ok);
    CHECK (! fsys::exists (W.data / "scratch" / "export") || fsys::is_empty (W.data / "scratch" / "export"));
    deleteVolatile (W, true);
    fsys::remove_all (W.src);                                                                  // even the original sources
    fsys::rename (W.exp1 / "Asset Test Kit.dudukitz", W.exp2 / "Renamed.dudukitz");
    sd::Kit k2; sd::LoadReport lr;
    CHECK (sd::openMonolith (jf (W.exp2 / "Renamed.dudukitz"), jf (W.vstCache), k2, lr));
    expectSame (ref, k2, "dudukitz");
}

TEST (Export, TAsset1_ReferencedPadPreset)
{
    World W ("x-pad");
    auto B = buildKit (W);
    sd::Pad pad = B.kit.pads[5];                                                               // rendered asset
    pad.layers.push_back (B.kit.pads[1].layers[0]);                                           // + an ordinary source
    pad.layers[0].velHi = 80; pad.layers[1].velLo = 81;
    pad.output = 3;
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    auto r = x.referencedPad (pad, true, "exp1", "Pads/Rendered.dudupad");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail);
    CHECK (r.ok); CHECK_EQ (r.dependsOn, 2);
    sd::Kit before = sd::Kit::makeDefault(); for (auto& p : before.pads) { p.used = false; p.layers.clear(); }
    before.pads[0] = pad; before.pads[0].notes = { { 36, 0 } };
    const auto ref = renderRef (before);
    deleteVolatile (W, false);
    sd::PadPreset pp; sd::LoadReport lr;
    CHECK (sd::loadPadPreset (jf (W.exp1 / "Pads" / "Rendered.dudupad"), pp, lr));
    sd::Kit after = sd::Kit::makeDefault(); for (auto& p : after.pads) { p.used = false; p.layers.clear(); }
    after.pads[0].notes = { { 36, 0 } };
    sd::applyPadPreset (after, 0, pp, true);
    after.pads[0].used = true;
    std::string err; CHECK (sldj::resolveAll (after, jf (W.exp1 / "Pads"), err)); sldt::note ("resolve", err);
    expectSame (ref, after, "dudupad");
}

TEST (Export, AssetIndependentFxAndMidiMapRoundTrip)
{
    World W ("x-fxmap");
    auto B = buildKit (W);
    sd::Pad p = B.kit.pads[0];
    { sd::Slot s; s.type = "comp"; s.params.set ("threshDb", -21.0); p.fx.push_back (s); }
    p.filter = { sd::FilterType::HighPass, 250.0, 0.2 };
    const auto fx = sd::fxPresetFromPad (p);
    const auto map = sd::midiMapFromKit (B.kit, "Test map");
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    auto rf = x.fxPreset (fx, "exp1", "Presets/Comp.dudufx"); CHECK (rf.ok);
    auto rm = x.midiMap (map, "exp1", "Maps/Test.dudumap"); CHECK (rm.ok);
    CHECK (! x.fxPreset (fx, "exp1", "Presets/Comp.dudufx").ok);                              // never overwrites
    deleteVolatile (W, true);                                                                  // no assets involved at all
    sd::FxPreset fx2; sd::LoadReport lr; CHECK (sd::fxPresetFromJson (jf (W.exp1 / "Presets" / "Comp.dudufx").loadFileAsString(), fx2, lr));
    sd::MidiMap m2; CHECK (sd::midiMapFromJson (jf (W.exp1 / "Maps" / "Test.dudumap").loadFileAsString(), m2, lr));
    CHECK_EQ (sd::fxPresetToJson (fx2).toStdString(), sd::fxPresetToJson (fx).toStdString());
    CHECK_EQ (sd::midiMapToJson (m2).toStdString(), sd::midiMapToJson (map).toStdString());
    // semantic check: applying the exported preset/map changes a kit exactly like applying the originals
    sd::Kit a = B.kit, b = B.kit;
    sd::applyFxPreset (a.pads[1], fx); sd::applyMidiMap (a, map);
    sd::applyFxPreset (b.pads[1], fx2); sd::applyMidiMap (b, m2);
    CHECK_EQ (sd::kitToJson (a, {}).toStdString(), sd::kitToJson (b, {}).toStdString());
}

// ---------------------------------------------------------------------------------------------------- N09 SLD-G1a-010/011
namespace
{
size_t visibleEntries (const fsys::path& p)   // ignores nothing: staging folders must be gone too
{
    size_t n = 0; std::error_code ec;
    for (auto it = fsys::directory_iterator (p, ec); ! ec && it != fsys::directory_iterator(); ++it) ++n;
    return n;
}
} // namespace

TEST (Export, N09_010_EveryLayerIsVerifiedBeforeCopyOrDedup)
{
    World W ("x-n010");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    // B is a DIFFERENT file that claims A's hash and PcmId: it must never silently become A
    auto k = B.kit;
    k.pads[1].layers[0].sample.fileHash = k.pads[0].layers[0].sample.fileHash;
    k.pads[1].layers[0].sample.pcmDigest = k.pads[0].layers[0].sample.pcmDigest;
    for (int mode = 0; mode < 2; ++mode)
    {
        auto r = mode == 0 ? x.collected (k, "exp1", "Claimed") : x.monolith (k, "exp1", "Claimed.dudukitz");
        CHECK (! r.ok);
        bool caught = false; for (auto& i : r.issues) caught |= i.where == "pad 2 layer 1" && i.code == "content_hash_mismatch";
        CHECK (caught);
    }
    CHECK_EQ (visibleEntries (W.exp1), (size_t) 0);
    // wrong PcmId with the right file hash; missing PcmId; a file that changed after it was recorded
    auto k2 = B.kit; k2.pads[2].layers[0].sample.pcmDigest = k2.pads[3].layers[0].sample.pcmDigest;
    CHECK (! x.collected (k2, "exp1", "WrongPcm").ok);
    auto k3 = B.kit; k3.pads[2].layers[0].sample.pcmDigest = {};
    { auto r = x.collected (k3, "exp1", "NoPcm"); CHECK (! r.ok); CHECK (! r.issues.empty() && r.issues[0].code == "no_recorded_pcm"); }
    { std::ofstream f (W.src / "Kicks" / "kick.wav", std::ios::binary | std::ios::app); f << "x"; }
    { auto r = x.monolith (B.kit, "exp1", "Stale.dudukitz"); CHECK (! r.ok); }
    CHECK_EQ (visibleEntries (W.exp1), (size_t) 0);
}

TEST (Export, N09_011_NoPartialExportOnAnyFailure)
{
    World W ("x-n011");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    // a staged copy is damaged after it was written: verification catches it, nothing is published, staging is removed
    x.testHook = [&] (const std::string& stage, const std::string& abs)
    {
        if (stage != "staged") return;
        for (auto& e : fsys::recursive_directory_iterator (fsys::path (abs))) if (e.path().extension() == ".aif") { std::ofstream o (e.path(), std::ios::app); o << "corrupt"; o.close(); CHECK (o.good()); break; }
    };
    { auto r = x.collected (B.kit, "exp1", "Damaged"); CHECK (! r.ok); for (auto& i : r.issues) sldt::note ("collected_issue", i.where + " " + i.code); }
    CHECK_EQ (visibleEntries (W.exp1), (size_t) 0);
    // a source changes between validation and the core archive writer: the writer refuses, nothing is published
    x.testHook = [&] (const std::string& stage, const std::string&) { if (stage == "validated") { std::ofstream o (W.src / "Hats" / "hat.aif", std::ios::app); o << "late"; o.close(); CHECK (o.good()); } };
    { auto r = x.monolith (B.kit, "exp1", "Late.dudukitz"); CHECK (! r.ok); for (auto& i : r.issues) sldt::note ("monolith_issue", i.where + " " + i.code); }
    CHECK_EQ (visibleEntries (W.exp1), (size_t) 0);
    // collisions: an existing destination is never replaced and nothing else is left behind
    x.testHook = nullptr;
    fsys::create_directories (W.exp1 / "Taken");
    std::ofstream (W.exp1 / "Taken.dudukitz") << "someone else's";
    CHECK (! x.collected (B.kit, "exp1", "Taken").ok);
    CHECK (! x.monolith (B.kit, "exp1", "Taken.dudukitz").ok);
    std::ifstream f (W.exp1 / "Taken.dudukitz"); std::string s; f >> s; CHECK_EQ (s, std::string ("someone"));
    CHECK_EQ (visibleEntries (W.exp1), (size_t) 2);
    // no staging folders or scratch remain anywhere
    for (auto& e : fsys::recursive_directory_iterator (W.base)) CHECK (e.path().filename().string().rfind (".sld-staging", 0) != 0);
}

// ================================================================================================= N17 SLD-G1a-023
// Integrated: the real exporter, foreign content at every name the export may use. Nothing foreign is overwritten,
// renamed or deleted; no export is published unless it is exactly what the app wrote and verified; residue is reported.
namespace
{
std::string n17bytes (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
struct Planted { fsys::path path; std::string bytes; fs::FileIdentity id; bool isDir = false; };
fs::FileIdentity n17id (const fsys::path& p)
{
    fs::RootRegistry r; fs::FileIdentity id;
    if (r.add ("x", s8 (p.parent_path()), fs::RootKind::Data).ok) { fs::SafeWriter w (r); w.identityOf ("x", s8 (p.filename()), id); }
    return id;
}
Planted plant (const fsys::path& p, const std::string& bytes)
{
    fsys::create_directories (p.parent_path()); { std::ofstream (p, std::ios::binary) << bytes; }
    return { p, bytes, n17id (p) };
}
void expectIntact (const Planted& x, const std::string& label)
{
    const bool ok = fsys::exists (x.path) && (x.isDir || n17bytes (x.path) == x.bytes) && n17id (x.path) == x.id;
    sldt::note (label, ok ? "intact (same identity and bytes)" : "CHANGED OR GONE");
    CHECK (ok);
}
void noteRetained (const kit::ExportResult& r)
{
#ifdef SLD_EXPORT_RETAINED
    for (auto& i : r.retained) sldt::note ("retained", i.where + " " + i.code + " " + i.detail.substr (0, 160));
#else
    (void) r;
#endif
}
std::string cacheNameOf (const fsys::path& archive)   // the pinned core extractor's deterministic cache folder name
{
    std::vector<sd::MonolithEntry> es; juce::StringArray pr;
    if (! sd::validateMonolith (jf (archive), es, pr)) return {};
    sd::Sha256 key;
    for (auto& e : es) { const auto n = e.name.toStdString(); key.update (n.data(), n.size()); const juce::uint64 v[3] = { e.crc, e.size, e.compressedSize }; key.update (v, sizeof (v)); }
    return key.finishHex().substr (0, 32);
}
} // namespace

// a foreign kit.dudukitz in the staging folder AND an archive build that fails (a source changes after validation)
TEST (Export, N17_023_ForeignOutputSurvivesAFailedArchiveBuild)
{
    World W ("x-n17-fail");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    Planted foreign;
    x.testHook = [&] (const std::string& stage, const std::string& abs)
    {
        if (stage != "validated") return;
        foreign = plant (fsys::path (abs) / "kit.dudukitz", "FOREIGN portable kit, not created by the app");
        std::ofstream o (W.src / "Hats" / "hat.aif", std::ios::app); o << "late";
    };
    auto r = x.monolith (B.kit, "exp1", "Failed.dudukitz");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail.substr (0, 120));
    noteRetained (r);
    CHECK (! r.ok);
    CHECK (! fsys::exists (W.exp1 / "Failed.dudukitz"));
    expectIntact (foreign, "foreign_kit");
#ifdef SLD_EXPORT_RETAINED
    CHECK (! r.retained.empty());
#endif
}

// an occupied staging target with otherwise valid sources: never overwritten
TEST (Export, N17_023_OccupiedStagedTargetIsNeverOverwritten)
{
    World W ("x-n17-occupied");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    Planted foreign;
    x.testHook = [&] (const std::string& stage, const std::string& abs) { if (stage == "validated") foreign = plant (fsys::path (abs) / "kit.dudukitz", "FOREIGN kit at the staging name"); };
    auto r = x.monolith (B.kit, "exp1", "Occupied.dudukitz");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail.substr (0, 120));
    noteRetained (r);
    expectIntact (foreign, "foreign_kit");
    CHECK (! r.ok); CHECK (! fsys::exists (W.exp1 / "Occupied.dudukitz"));   // exclusive creation refuses the taken name
}

// the app's archive is replaced by a foreign file after it was written: never published, the foreign file never deleted
TEST (Export, N17_023_ReplacementAfterTheWriteIsNeitherPublishedNorDeleted)
{
    World W ("x-n17-replaced");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    Planted foreign;
    x.testHook = [&] (const std::string& stage, const std::string& abs)
    {
        if (stage != "staged") return;
        auto tmp = plant (W.base / "elsewhere.tmp", "FOREIGN replacement");
        fsys::rename (tmp.path, fsys::path (abs) / "kit.dudukitz");                    // atomic replace of the app's file
        foreign = { fsys::path (abs) / "kit.dudukitz", tmp.bytes, tmp.id };
    };
    auto r = x.monolith (B.kit, "exp1", "Replaced.dudukitz");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail.substr (0, 120));
    noteRetained (r);
    CHECK (! r.ok);
    CHECK (! fsys::exists (W.exp1 / "Replaced.dudukitz"));
    expectIntact (foreign, "foreign_replacement");
}

// the app's archive is damaged in place after it was written: verification refuses it, nothing is published
TEST (Export, N17_023_DamagedStagedArchiveIsNotPublished)
{
    World W ("x-n17-damaged");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    x.testHook = [&] (const std::string& stage, const std::string& abs)
    {
        if (stage != "staged") return;
        std::fstream f (fsys::path (abs) / "kit.dudukitz", std::ios::in | std::ios::out | std::ios::binary);
        f.seekp (200); f.put ('\x5a'); f.put ('\x5a');
    };
    auto r = x.monolith (B.kit, "exp1", "Damaged.dudukitz");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail.substr (0, 120));
    noteRetained (r);
    CHECK (! r.ok);
    CHECK (! fsys::exists (W.exp1 / "Damaged.dudukitz"));
}

// a pre-existing folder at the core extractor's deterministic cache name (with a stamp and a "sample"), a foreign
// file at the name the library's own extraction would use, and an unknown temp file in the staging folder
TEST (Export, N17_023_PreexistingScratchContentIsRetainedAndReported)
{
    World W ("x-n17-scratch");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    fsys::path stagedDir; Planted stamp, sample, tempFile, ownName;
    x.testHook = [&] (const std::string& stage, const std::string& abs)
    {
        if (stage == "validated") tempFile = plant (fsys::path (abs) / "kit_temp1a2b3c4d.dudukitz", "FOREIGN temporary file");
        if (stage == "staged") stagedDir = fsys::path (abs);
        if (stage == "scratch")
        {
            const auto cache = cacheNameOf (stagedDir / "kit.dudukitz");
            CHECK (! cache.empty());
            stamp = plant (fsys::path (abs) / cache / "complete", "FOREIGN cache stamp");
            sample = plant (fsys::path (abs) / cache / "1.wav", "FOREIGN cached sample");
        }
    };
    auto r = x.monolith (B.kit, "exp1", "Scratch.dudukitz");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail.substr (0, 120));
    noteRetained (r);
    expectIntact (stamp, "foreign_cache_stamp"); expectIntact (sample, "foreign_cache_sample"); expectIntact (tempFile, "foreign_temp_file");
    CHECK (r.ok);                                     // unknown residue does not stop a verified export
#ifdef SLD_EXPORT_RETAINED
    CHECK (r.retained.size() == 2);                   // both private folders keep foreign content, both reported
#endif
    if (r.ok) { sd::Kit k2; sd::LoadReport lr; CHECK (sd::openMonolith (jf (W.exp1 / "Scratch.dudukitz"), jf (W.vstCache), k2, lr)); CHECK (lr.ok && lr.padErrors.isEmpty()); }
    // a foreign file at the library's own extraction name: never overwritten
    x.testHook = [&] (const std::string& stage, const std::string& abs) { if (stage == "scratch") ownName = plant (fsys::path (abs) / "1.wav", "FOREIGN file at an extraction name"); };
    auto r2 = x.monolith (B.kit, "exp1", "Scratch2.dudukitz");
    for (auto& i : r2.issues) sldt::note ("issue2", i.where + " " + i.code + " " + i.detail.substr (0, 120));
    noteRetained (r2);
    expectIntact (ownName, "foreign_at_extraction_name");
}

// the library's archive is byte-for-byte what the pinned core writer produces for the same kit, and the core opens it
TEST (Export, N17_023_ArchiveBytesEqualThePinnedCoreWriter)
{
    World W ("x-n17-bytes");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    auto r = x.monolith (B.kit, "exp1", "Library.dudukitz");
    for (auto& i : r.issues) sldt::note ("issue", i.where + " " + i.code + " " + i.detail.substr (0, 120));
    CHECK (r.ok);
    fsys::create_directories (W.base / "CoreOut");
    juce::String err; CHECK (sd::writeMonolith (B.kit, jf (W.base / "CoreOut" / "Core.dudukitz"), err));
    const auto a = n17bytes (W.exp1 / "Library.dudukitz"), b = n17bytes (W.base / "CoreOut" / "Core.dudukitz");
    sldt::note ("sizes", std::to_string (a.size()) + " / " + std::to_string (b.size()));
    CHECK (! a.empty()); CHECK (a == b);
    sldt::note ("copied_shared", std::to_string (r.copied) + " / " + std::to_string (r.shared));
}

// ================================================================================================= ADV18 (N18 review)
// Independent adversarial review of d6d383b. A test that demonstrates a counterexample FAILS against d6d383b.
namespace
{
std::string adv18Bytes (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
void adv18Notes (const kit::ExportResult& r, const std::string& tag)
{
    for (auto& i : r.issues) sldt::note (tag + "_issue", i.where + " " + i.code + " " + i.detail.substr (0, 160));
    for (auto& i : r.retained) sldt::note (tag + "_retained", i.where + " " + i.code + " " + i.detail.substr (0, 160));
}
// G6 oracle: if an archive was published it must be exactly the verified bytes and accepted by the pinned validator
void expectPublishedIsVerified (const kit::ExportResult& r, const fsys::path& pub, const std::string& verified)
{
    sldt::note ("export", r.ok ? "ok (published)" : "refused");
    if (! fsys::exists (pub)) { CHECK (! r.ok); return; }
    const auto got = adv18Bytes (pub);
    std::vector<sd::MonolithEntry> es; juce::StringArray pr;
    const bool core = sd::validateMonolith (jf (pub), es, pr);
    sldt::note ("published_vs_verified_bytes", std::to_string (got.size()) + " / " + std::to_string (verified.size()) + (got == verified ? " (equal)" : " (DIFFERENT)"));
    sldt::note ("pinned_core_validator_on_published", core ? "accepted" : "REJECTED: " + pr.joinIntoString ("; ").toStdString());
    CHECK (got == verified);
    CHECK (core);
}
} // namespace

// ADV18-6 (G6). The verified archive is released before publication: the held read handle is CLOSED ("publication
// needs the file un-held") and publishOwned re-checks identity and link count only - never the bytes. A change of the
// staged archive between its verification and the rename is published. Windows: between closeReadHandle(ah) and
// publishOwned's open nothing denies writing; publishOwned's own handle shares READ|WRITE.
TEST (Export, ADV18_ArchiveChangedAfterVerificationIsPublished)
{
    World W ("x-adv18-postverify");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    fsys::path stagedDir; std::string verified; bool appended = false;
    x.testHook = [&] (const std::string& stage, const std::string& abs)
    {
        if (stage == "staged") stagedDir = fsys::path (abs);
        if (stage == "scratch") verified = adv18Bytes (stagedDir / "kit.dudukitz");      // after the hash re-check
    };
    W.w->testHook = [&] (const std::string& at)
    {
        if (at != "publish_validated" || stagedDir.empty()) return;
        std::ofstream o (stagedDir / "kit.dudukitz", std::ios::binary | std::ios::app); o << "BYTES APPENDED AFTER VERIFICATION";
    };
    auto r = x.monolith (B.kit, "exp1", "PostVerify.dudukitz");
    W.w->testHook = nullptr;
    adv18Notes (r, "monolith");
    expectPublishedIsVerified (r, W.exp1 / "PostVerify.dudukitz", verified);
}

// ADV18-7 (G6, POSIX; on Windows the held handle denies writing in this window). Extraction reads only the entries
// listed by the earlier path-based validateMonolith; bytes changed after the hash re-check outside those entries
// (here: appended) are never seen and are published.
TEST (Export, ADV18_ArchiveChangedDuringExtractionIsPublished)
{
    World W ("x-adv18-extract");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    fsys::path stagedDir; std::string verified;
    x.testHook = [&] (const std::string& stage, const std::string& abs)
    {
        if (stage == "staged") stagedDir = fsys::path (abs);
        if (stage == "scratch")
        {
            verified = adv18Bytes (stagedDir / "kit.dudukitz");
            std::ofstream o (stagedDir / "kit.dudukitz", std::ios::binary | std::ios::app); o << "TRAILING";
        }
    };
    auto r = x.monolith (B.kit, "exp1", "Extract.dudukitz");
    adv18Notes (r, "monolith");
    expectPublishedIsVerified (r, W.exp1 / "Extract.dudukitz", verified);
}

// ADV18-8. Same gap for the collected folder: the staged samples are verified (worker ContentHash + PcmId), then
// publishOwned validates names/identities only; a sample changed in place before the rename is published.
TEST (Export, ADV18_CollectedSampleChangedAfterVerificationIsPublished)
{
    World W ("x-adv18-collected");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    fsys::path stageAbs; fsys::path changed;
    x.testHook = [&] (const std::string& stage, const std::string& abs) { if (stage == "staged") stageAbs = fsys::path (abs); };
    W.w->testHook = [&] (const std::string& at)
    {
        if (at != "publish_validated" || stageAbs.empty() || ! changed.empty()) return;
        for (auto& e : fsys::recursive_directory_iterator (stageAbs))
            if (e.path().extension() == ".wav") { changed = e.path().filename(); std::fstream f (e.path(), std::ios::in | std::ios::out | std::ios::binary); f.seekp (300); f.put ('\x5a'); f.put ('\x5a'); break; }
    };
    auto r = x.collected (B.kit, "exp1", "Collected");
    W.w->testHook = nullptr;
    adv18Notes (r, "collected");
    sldt::note ("changed_in_staging", changed.string());
    if (r.ok)
    {
        sd::LoadReport lr; auto k2 = sd::kitFromJson (jf (W.exp1 / "Collected" / "Asset Test Kit.dudukit").loadFileAsString(), lr);
        int bad = 0;
        for (int p = 0; p < sd::kMaxPads; ++p)
            for (size_t l = 0; l < k2.pads[(size_t) p].layers.size(); ++l)
            {
                const auto f = jf (W.exp1 / "Collected").getChildFile (k2.pads[(size_t) p].layers[l].sample.relPath);
                if (sd::fileSha256 (f) != B.kit.pads[(size_t) p].layers[l].sample.fileHash) { ++bad; sldt::note ("published_hash_mismatch", f.getFullPathName().toStdString()); }
            }
        sldt::note ("published_layers_not_matching_their_recorded_hash", std::to_string (bad));
        CHECK_EQ (bad, 0);
    }
}

// held (G6): a source changed in place between the planning pass and the streaming pass WITH the same size and the
// same CRC-32 (5-byte XOR with the CRC generator) passes the producer's size/CRC check; the extraction re-verification
// (ContentHash) must refuse it and nothing is published
TEST (Export, ADV18_SourceChangedWithSameCrcBetweenPassesIsNotPublished)
{
    World W ("x-adv18-crc");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    bool armed = false, done = false;
    const auto kick = W.src / "Kicks" / "kick.wav";
    x.testHook = [&] (const std::string& stage, const std::string&) { if (stage == "validated") armed = true; };
    W.w->testHook = [&] (const std::string& at)
    {
        if (! armed || done || at != "after_first_chunk") return;
        done = true;                                       // the archive stream has started; kick.wav is streamed next
        const std::uint8_t pat[5] = { 0x41, 0x06, 0x71, 0xDB, 0x01 };
        std::fstream f (kick, std::ios::in | std::ios::out | std::ios::binary);
        for (int i = 0; i < 5; ++i) { f.seekg (2000 + i); const int c = f.get(); f.seekp (2000 + i); f.put ((char) (c ^ pat[i])); }
    };
    const auto before = sd::fileSha256 (jf (kick));
    auto r = x.monolith (B.kit, "exp1", "SameCrc.dudukitz");
    W.w->testHook = nullptr;
    adv18Notes (r, "monolith");
    sldt::note ("source_changed", sd::fileSha256 (jf (kick)) != before ? "yes (same size, same CRC-32)" : "no");
    CHECK (done);
    CHECK (! r.ok);
    CHECK (! fsys::exists (W.exp1 / "SameCrc.dudukitz"));
}

// held (G6): duplicate samples (dedup), case-insensitive name collisions, a stem that already looks like a collision
// suffix, a stem with a trailing space and characters the core strips: the library archive equals the pinned core writer's
TEST (Export, ADV18_ArchiveEqualsCoreWithDuplicatesAndNameCollisions)
{
    World W ("x-adv18-names");
    const double r = 48000;
    const std::vector<fsys::path> files = { W.src / "A" / "kick.wav", W.src / "B" / "kick.wav", W.src / "C" / "KICK.wav",
                                            W.src / "D" / "x .wav", W.src / "E" / "a#b,c;d.wav", W.src / "F" / "kick-2.wav" };
    // (a reserved Windows name such as CON.wav is refused earlier by the library's path rules: not reachable here)
    for (size_t i = 0; i < files.size(); ++i) sldj::writeAudio (jf (files[i]), { sldj::noise (3000, (unsigned) (21 + i)) }, r, 16);
    sd::Kit k = sd::Kit::makeDefault(); k.name = "Names";
    for (auto& p : k.pads) { p.used = false; p.layers.clear(); }
    for (size_t i = 0; i <= files.size(); ++i)
    {
        auto& p = k.pads[i]; p.used = true; p.notes = { { 36 + (int) i, 0 } };
        sd::Layer l; l.sample.absPath = jf (files[i == files.size() ? 0 : i]).getFullPathName(); p.layers = { l };   // last pad: duplicate
    }
    CHECK (identifyKit (W, k));
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    auto res = x.monolith (k, "exp1", "Names.dudukitz");
    adv18Notes (res, "monolith");
    CHECK (res.ok);
    fsys::create_directories (W.base / "CoreOut");
    juce::String err; CHECK (sd::writeMonolith (k, jf (W.base / "CoreOut" / "Core.dudukitz"), err));
    const auto a = adv18Bytes (W.exp1 / "Names.dudukitz"), b = adv18Bytes (W.base / "CoreOut" / "Core.dudukitz");
    std::vector<sd::MonolithEntry> es; juce::StringArray pr; sd::validateMonolith (jf (W.exp1 / "Names.dudukitz"), es, pr);
    std::string names; for (auto& e : es) names += e.name.toStdString() + " ";
    sldt::note ("entries", names);
    sldt::note ("copied_shared", std::to_string (res.copied) + " / " + std::to_string (res.shared));
    CHECK (! a.empty()); CHECK (a == b);
}

// ================================================================================================= ADV18R3 (N18 review, round 3)
// Independent adversarial review of 2c86974. A test that demonstrates a counterexample FAILS against 2c86974.
namespace
{
void r3Notes (const kit::ExportResult& r, const std::string& tag)
{
    for (auto& i : r.issues) sldt::note (tag + "_issue", i.where + " " + i.code + " " + i.detail.substr (0, 220));
    for (auto& i : r.retained) sldt::note (tag + "_retained", i.where + " " + i.code + " " + i.detail.substr (0, 220));
}
std::string r3Bytes (const fsys::path& p) { std::ifstream f (p, std::ios::binary); return std::string ((std::istreambuf_iterator<char> (f)), {}); }
} // namespace

// ADV18R3-1 (G6, end to end). The archive is re-hashed only after it is visible under the export name. If that check
// fails and the private original name is occupied meanwhile (same-user process), the move back is refused (correctly,
// no replace) and the UNVERIFIED archive stays under the user's export name; the export reports failure.
TEST (Export, ADV18R3_BlockedMoveBackLeavesAnUnverifiedArchiveAtTheExportName)
{
    World W ("x-r3-rbblock");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    fsys::path stagedDir; std::string verified; bool appended = false;
    x.testHook = [&] (const std::string& stage, const std::string& abs)
    {
        if (stage == "staged") stagedDir = fsys::path (abs);
        if (stage == "scratch") verified = r3Bytes (stagedDir / "kit.dudukitz");
    };
    W.w->testHook = [&] (const std::string& at)
    {
        if (at != "published" || stagedDir.empty()) return;
        // N18 adaptation: the publication now sits under its private ".sld-pub-*" name here (see test_adversarial_n18r3)
        fsys::path priv; for (auto& e : fsys::directory_iterator (W.exp1)) if (e.path().filename().string().rfind (".sld-pub-", 0) == 0) priv = e.path();
        { std::ofstream o (priv, std::ios::binary | std::ios::app); o << "FOREIGN BYTES"; o.flush(); appended = ! priv.empty() && o.good(); }
        { std::ofstream o (stagedDir / "kit.dudukitz", std::ios::binary); o << "occupies the private name"; }
    };
    auto r = x.monolith (B.kit, "exp1", "Blocked.dudukitz");
    W.w->testHook = nullptr;
    r3Notes (r, "monolith");
    const bool there = fsys::exists (W.exp1 / "Blocked.dudukitz");
    sldt::note ("export", r.ok ? "ok" : "refused");
    sldt::note ("foreign_append", appended ? "written (POSIX: no deny-write)" : "denied (the archive is held deny-write)");
    sldt::note ("export_name", there ? (r3Bytes (W.exp1 / "Blocked.dudukitz") == verified ? "verified bytes" : "UNVERIFIED bytes (" + std::to_string (fsys::file_size (W.exp1 / "Blocked.dudukitz")) + " B)") : "(nothing)");
    if (appended) CHECK (! r.ok);
    CHECK (! there || r3Bytes (W.exp1 / "Blocked.dudukitz") == verified);
}

// held (G6): a staged sample changed in place right AFTER the rename of the collected folder (before the content
// check) - the folder is moved back, nothing is published, the staging is cleaned (the changed file is the app's own)
TEST (Export, ADV18R3_CollectedSampleChangedAfterTheRenameIsMovedBack)
{
    World W ("x-r3-collected");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    std::string changed;
    W.w->testHook = [&] (const std::string& at)
    {
        if (at != "published" || ! changed.empty()) return;
        fsys::path priv; for (auto& e : fsys::directory_iterator (W.exp1)) if (e.path().filename().string().rfind (".sld-pub-", 0) == 0) priv = e.path();   // N18 adaptation
        if (priv.empty()) return;
        for (auto& e : fsys::recursive_directory_iterator (priv))
            if (e.path().extension() == ".wav") { changed = e.path().filename().string(); std::fstream f (e.path(), std::ios::in | std::ios::out | std::ios::binary); f.seekp (200); f.put ('\x11'); break; }
    };
    auto r = x.collected (B.kit, "exp1", "Coll");
    W.w->testHook = nullptr;
    r3Notes (r, "collected");
    sldt::note ("changed", changed);
    CHECK (! changed.empty());
    CHECK (! r.ok);
    CHECK (! fsys::exists (W.exp1 / "Coll"));
    std::string left; for (auto& e : fsys::directory_iterator (W.exp1)) left += e.path().filename().string() + " ";
    sldt::note ("export_root_after", left);
    CHECK (left.empty());
}

// held (G6 / G1): a clean monolith export publishes the verified bytes and leaves nothing in the export root
TEST (Export, ADV18R3_MonolithLeavesOnlyThePublication)
{
    World W ("x-r3-clean");
    auto B = buildKit (W);
    kit::Exporter x (W.reg, *W.w, *W.pool, "data");
    auto r = x.monolith (B.kit, "exp1", "Clean.dudukitz");
    r3Notes (r, "monolith");
    CHECK (r.ok); CHECK (r.retained.empty());
    std::string left; for (auto& e : fsys::directory_iterator (W.exp1)) left += e.path().filename().string() + " ";
    sldt::note ("export_root_after", left);
    CHECK_EQ (left, std::string ("Clean.dudukitz "));
}
