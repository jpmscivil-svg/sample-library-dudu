// sld_fullrun: one complete library session for the file-write and socket monitors (G1a, N01 §4 "a G1a test monitors
// file writes during a full run and fails on any write outside data, assets or export roots"; C-4 "0 connections").
//   sld_fullrun --setup <base>   creates synthetic sources (NOT monitored: this is the owner's existing library)
//   sld_fullrun --run <base>     the monitored session: roots, stores + migrations + backup, scan through workers
//                                (preflight, hash, fingerprint), quarantine, assets, every export format, validation
// The monitor (strace on Linux, Process Monitor on Windows) runs around --run only.
#include "fs/SafeWriter.h"
#include "kit/Export.h"
#include "store/Stores.h"
#include "worker/Dispatcher.h"
#include "sd/Render.h"
#include "sd/Presets.h"
#include <cstdio>
#include <filesystem>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
juce::File jf (const fsys::path& p) { return juce::File (juce::String::fromUTF8 (s8 (p).c_str())); }
int fail (const std::string& m) { std::fprintf (stderr, "FULLRUN FAIL: %s\n", m.c_str()); return 1; }

void writeWav (const fsys::path& f, int frames, unsigned seed, double rate, int bits, int ch)
{
    fsys::create_directories (f.parent_path());
    juce::AudioBuffer<float> b (ch, frames);
    std::uint64_t x = 0x9E3779B97F4A7C15ull ^ seed;
    for (int c = 0; c < ch; ++c)
        for (int i = 0; i < frames; ++i) { x ^= x >> 12; x ^= x << 25; x ^= x >> 27; b.setSample (c, i, (float) (0.5 * std::exp (-i / (0.05 * rate)) * (((x * 0x2545F4914F6CDD1Dull) >> 40) / 8388608.0 - 1.0))); }
    juce::WavAudioFormat fmt;
    std::unique_ptr<juce::OutputStream> os = std::make_unique<juce::FileOutputStream> (jf (f));
    auto w = fmt.createWriterFor (os, juce::AudioFormatWriterOptions {}.withSampleRate (rate).withNumChannels (ch).withBitsPerSample (bits));
    w->writeFromAudioSampleBuffer (b, 0, frames);
}

int setup (const fsys::path& base)
{
    fsys::remove_all (base);
    const auto src = base / "Samples";
    for (int i = 0; i < 24; ++i)
        writeWav (src / ("Folder " + std::to_string (i % 4)) / ("sample " + std::to_string (i) + ".wav"), 4000 + 300 * i, (unsigned) i + 1, i % 2 ? 44100 : 48000, i % 3 ? 24 : 16, 1 + i % 2);
    std::FILE* f = std::fopen (s8 (src / "not audio.wav").c_str(), "wb"); if (f) { std::fputs ("this is not a wav file", f); std::fclose (f); }
    for (auto d : { "AppData", "Assets", "Exports" }) fsys::create_directories (base / d);
    std::printf ("setup ok: %s\n", s8 (base).c_str());
    return 0;
}

int run (const fsys::path& base, const std::string& exe, bool negativeControl)
{
    fs::RootRegistry reg;
    if (! reg.add ("src", s8 (base / "Samples"), fs::RootKind::Source).ok) return fail ("src root");
    if (! reg.add ("data", s8 (base / "AppData"), fs::RootKind::Data).ok) return fail ("data root");
    if (! reg.add ("assets", s8 (base / "Assets"), fs::RootKind::Assets).ok) return fail ("assets root");
    if (! reg.add ("exp", s8 (base / "Exports"), fs::RootKind::Export).ok) return fail ("export root");
    fs::SafeWriter w (reg);
    store::UserData ud; if (auto r = ud.open (reg, "data"); ! r.ok) return fail ("userdata " + r.message);
    store::Index idx; if (auto r = idx.open (reg, "data"); ! r.ok) return fail ("index " + r.message);
    worker::WorkerPool pool (exe, &w, "data");
    worker::Quarantine q (idx.db());
    worker::Dispatcher d (pool, q, reg);
    // scan every file through the workers
    sd::Kit kit = sd::Kit::makeDefault(); kit.name = "Full run";
    for (auto& p : kit.pads) { p.used = false; p.layers.clear(); }
    int n = 0, ok = 0, rejected = 0;
    std::vector<fsys::path> files;
    for (auto& e : fsys::recursive_directory_iterator (base / "Samples")) if (e.is_regular_file()) files.push_back (e.path());
    std::sort (files.begin(), files.end());
    for (auto& f : files)
    {
        const auto path = s8 (f); ++n;
        auto pre = d.run ("preflight", path, "src:" + s8 (fsys::relative (f, base / "Samples")));
        if (pre.status != worker::ItemResult::Done || ! pre.call.result.get ("supported").b) { ++rejected; continue; }
        const auto id = kit::identify (pool, reg, path, true);
        if (! id.ok) { ++rejected; continue; }
        idx.db().run ("INSERT INTO files (root_id, rel_path, size, content_hash, pcm_id, generation) VALUES ('src',?,?,?,?,1)",
                      { s8 (fsys::relative (f, base / "Samples")), (std::int64_t) fsys::file_size (f), id.contentHash, id.pcmId });
        ud.db().run ("INSERT OR IGNORE INTO item_user (pcm_id, favourite, rating, updated_at) VALUES (?,?,?,?)", { id.pcmId, (std::int64_t) (n % 2), (std::int64_t) (n % 6), (std::int64_t) n });
        if (ok < 8)
        {
            auto& p = kit.pads[(size_t) ok]; p.used = true; p.name = "P" + juce::String (ok + 1); p.notes = { { 36 + ok, 0 } }; p.output = ok % 3;
            sd::Layer l; l.sample.absPath = juce::String::fromUTF8 (path.c_str()); l.sample.fileHash = id.contentHash; l.sample.pcmDigest = id.pcmId; p.layers = { l };
        }
        ++ok;
    }
    std::printf ("scanned %d files: %d ok, %d rejected\n", n, ok, rejected);
    if (ok < 8 || rejected != 1) return fail ("scan results");
    // backup of all user data
    std::string rel; if (auto r = ud.writeBackup (w, "data", "fullrun", rel); ! r.ok) return fail ("backup " + r.message);
    // a rendered asset
    {
        std::vector<std::vector<std::shared_ptr<const sd::SampleData>>> smp ((size_t) sd::kMaxPads);
        smp[0].push_back (sd::decodeSample (juce::File (kit.pads[0].layers[0].sample.absPath)).data);  // render path (render worker in L0b)
        std::vector<float> L, R; sd::RenderPadOptions o;
        if (! sd::renderPad (kit, 0, smp, o, L, R).ok) return fail ("render");
        juce::AudioBuffer<float> b (2, (int) L.size()); b.copyFrom (0, 0, L.data(), (int) L.size()); b.copyFrom (1, 0, R.data(), (int) R.size());
        juce::MemoryBlock mb;
        {
            std::unique_ptr<juce::OutputStream> os = std::make_unique<juce::MemoryOutputStream> (mb, false);
            juce::WavAudioFormat fmt;
            auto wr = fmt.createWriterFor (os, juce::AudioFormatWriterOptions {}.withSampleRate (o.sampleRate).withNumChannels (2).withBitsPerSample (24));
            wr->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
        }
        kit::AssetStore as (reg, w, "assets"); kit::AssetRef ar;
        if (! as.put (std::vector<std::uint8_t> ((const std::uint8_t*) mb.getData(), (const std::uint8_t*) mb.getData() + mb.getSize()), "rendered", ".wav", ar).ok) return fail ("asset");
        const auto aid = kit::identify (pool, reg, ar.absPath, true);
        auto& p = kit.pads[8]; p.used = true; p.name = "Rendered"; p.notes = { { 44, 0 } };
        sd::Layer l; l.sample.absPath = juce::String::fromUTF8 (ar.absPath.c_str()); l.sample.fileHash = aid.contentHash; l.sample.pcmDigest = aid.pcmId; p.layers = { l };
    }
    // every export format
    kit::Exporter x (reg, w, pool, "data");
    if (! x.referencedKit (kit, "exp", "Referenced/Full run.dudukit").ok) return fail ("referenced kit");
    if (! x.collected (kit, "exp", "Collected").ok) return fail ("collected");
    if (! x.monolith (kit, "exp", "Full run.dudukitz").ok) return fail ("monolith");
    if (! x.referencedPad (kit.pads[8], true, "exp", "Pads/Rendered.dudupad").ok) return fail ("pad preset");
    {
        sd::Pad fxPad = kit.pads[8]; sd::Slot sl; sl.type = "comp"; sl.params.set ("threshDb", -21.0); fxPad.fx.push_back (sl);
        if (! x.fxPreset (sd::fxPresetFromPad (fxPad), "exp", "Presets/Comp.dudufx").ok) return fail ("fx preset");
        if (! x.midiMap (sd::midiMapFromKit (kit, "Full run map"), "exp", "Maps/Full run.dudumap").ok) return fail ("midi map");
    }
    if (negativeControl)
    {   // N09 SLD-G1a-014: the monitor's negative control runs AFTER a complete, successful session, so the session's
        // own result is unchanged (exit 0) and only the monitor can turn it into a failure: one deliberate write into
        // the SOURCE root, outside every allowed root
        std::FILE* f = std::fopen (s8 (base / "Samples" / "planted-by-negative-control.txt").c_str(), "wb");
        if (! f) return fail ("negative control could not plant");
        std::fputs ("x", f); std::fclose (f);
        std::printf ("negative control planted\n");
    }
    {   // N09 SLD-G1a-014: the LAST act of the session is a write of a known sentinel inside the data root. The monitor
        // fails unless it sees this write, which proves the capture covered the whole session (a capture stopped
        // early once lost the session's final events on Windows).
        std::FILE* f = std::fopen (s8 (base / "AppData" / "zz-monitor-tail-sentinel.txt").c_str(), "wb");
        if (! f) return fail ("tail sentinel");
        std::fputs ("end", f); std::fclose (f);
    }
    std::printf ("full run ok\n");
    return 0;
}
} // namespace

namespace n19b
{
int digest (const std::string& dir, const std::string& out);
int usnStart (const std::string& dir, const std::string& out);
int usnEnd (const std::string& startFile, const std::string& dir, const std::string& out);
int setup (const std::string& base);
int run (const std::string& base, const std::string& exe);
}

int main (int argc, char** argv)
{
    // N19 §6 B (design D2 4.6): the controlled Windows source-protection run (see N19B.cpp)
    const std::string mode = argc >= 2 ? argv[1] : "";
    if (mode == "--n19b-setup" && argc >= 3) return n19b::setup (argv[2]);
    if (mode == "--n19b-digest" && argc >= 4) return n19b::digest (argv[2], argv[3]);
    if (mode == "--n19b-usn-start" && argc >= 4) return n19b::usnStart (argv[2], argv[3]);
    if (mode == "--n19b-usn-end" && argc >= 5) return n19b::usnEnd (argv[2], argv[3], argv[4]);
    if (mode == "--n19b-run" && argc >= 4) return n19b::run (argv[2], argv[3]);
    if (argc >= 3 && std::string (argv[1]) == "--setup") return setup (fsys::path (std::u8string ((const char8_t*) argv[2])));
    if (argc >= 4 && std::string (argv[1]) == "--run")
        return run (fsys::path (std::u8string ((const char8_t*) argv[2])), argv[3], argc >= 5 && std::string (argv[4]) == "--negative-control");
    std::fprintf (stderr, "usage: sld_fullrun --setup <base> | --run <base> <product exe>\n");
    return 64;
}
