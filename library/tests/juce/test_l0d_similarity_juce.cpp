// L0d D1 through the whole stack: index -> descriptor in a scan worker after indexing -> similarity query with an
// explanation; an external one-shot reference outside every root, analysed by a worker. Synthetic files only.
#include "T.h"
#include "AppModel.h"
#include "JuceUtil.h"
#include <cmath>
#include <filesystem>
#include <fstream>

namespace fsys = std::filesystem;
using namespace sld;

namespace
{
constexpr double kPiT = 3.14159265358979323846;   // MSVC has no M_PI by default
std::string s8 (const fsys::path& p) { const auto u = p.u8string(); return std::string (u.begin(), u.end()); }
juce::File jf (const fsys::path& p) { return juce::File (juce::String (p.u8string().c_str())); }
std::vector<float> kick (double f0, double decay, double gain, double rate)
{
    std::vector<float> x ((size_t) (rate * 0.6)); double ph = 0;
    for (size_t i = 0; i < x.size(); ++i) { const double t = i / rate; ph += 2 * kPiT * f0 * (1 + 2.5 * std::exp (-t / 0.02)) / rate; x[i] = (float) (gain * std::sin (ph) * std::exp (-t / decay)); }
    return x;
}
} // namespace

TEST (L0dSimilarityJuce, NeighboursComeFromWorkerDescriptorsAndAnOutsideReferenceWorks)
{
    const fsys::path base (sldt::tempDir ("l0d-sim"));
    const double r = 48000;
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Kicks" / ("k" + std::to_string (i) + ".wav")), { kick (45 + 4 * i, 0.2 + 0.02 * i, 0.6, r) }, r, 24);
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Hats" / ("h" + std::to_string (i) + ".wav")), { sldj::noise (8000, 70 + (unsigned) i, 0.5f, 0.02) }, r, 24);
    for (int i = 0; i < 6; ++i) sldj::writeAudio (jf (base / "Src" / "Pads" / ("p" + std::to_string (i) + ".wav")), { sldj::sine (96000, 110.0 * (1 + i * 0.1), r, 0.4f) }, r, 24);
    sldj::writeAudio (jf (base / "Elsewhere" / "my kick.wav"), { kick (50, 0.22, 0.7, r) }, r, 24);   // outside every root
    app::AppModel m; std::string err;
    CHECK (m.open (s8 (base / "Data"), SLD_PRODUCT_EXE, err));
    CHECK (m.addSource (s8 (base / "Src")).ok);
    std::string root; for (auto& x : m.roots()) if (x.kind == "source") root = x.id;
    CHECK (m.scanSource (root).completed);
    const auto d = m.describe (100);
    sldt::note ("describe", std::to_string (d.described) + " analysed, " + std::to_string (d.remaining) + " left, " + std::to_string (d.failed) + " failed");
    CHECK (d.described == 18); CHECK (d.remaining == 0); CHECK (d.failed == 0);
    CHECK (m.index().db().scalarInt ("SELECT max (length (vec)) FROM audio_descriptors").value_or (999) == 129);   // L-P7 (B3-11: a 129-byte BLOB; pages gated by the bench)
    app::AppModel::DiscoverFilter f; f.text = "k0";
    const auto rows = m.discoverPage (f, 0, 5);
    CHECK (rows.size() == 1);
    app::AppModel::SimilarQuery q; q.k = 5;
    std::string e;
    const auto hits = m.similarTo (rows[0], q, &e);
    CHECK (e.empty()); CHECK (hits.size() == 5);
    int kicks = 0; for (auto& h : hits) { kicks += h.row.rel.rfind ("Kicks/", 0) == 0; CHECK (h.row.rel != rows[0].rel); CHECK (std::abs (h.share[0] + h.share[1] + h.share[2] - 1.0f) < 1e-3f); }
    sldt::note ("kick_neighbours", std::to_string (kicks) + " of 5");
    CHECK (kicks == 5);
    const auto ext = m.similarToFile (s8 (base / "Elsewhere" / "my kick.wav"), q, &e);
    CHECK (e.empty()); CHECK (ext.size() == 5);
    int ek = 0; for (auto& h : ext) ek += h.row.rel.rfind ("Kicks/", 0) == 0;
    sldt::note ("external_kick_neighbours", std::to_string (ek) + " of 5");
    CHECK (ek >= 4);
    CHECK (! fsys::exists (base / "Elsewhere" / "my kick.wav.tmp"));            // nothing written beside the reference
    // new audio after indexing: the next scan identifies it, and only it is analysed
    sldj::writeAudio (jf (base / "Src" / "Hats" / "h0.wav"), { sldj::noise (8000, 999, 0.5f, 0.02) }, r, 24);   // new audio at that place
    CHECK (m.scanSource (root).completed);
    const auto d2 = m.describe (100);
    CHECK (d2.described == 1); CHECK (d2.remaining == 0);
    CHECK (m.close());
}
