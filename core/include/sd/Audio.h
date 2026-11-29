// Sampler Dudu – sample decoding, DUDU-PCM-2 fingerprint, asset resolution and the process-wide sample store.
// Runs on loader/message threads only – never on the audio thread.
#pragma once
#include "sd/Kit.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace sd
{
// Decoded, immutable sample. Planar float with zero padding on both sides so interpolators never bounds-check.
struct SampleData
{
    static constexpr int kPad = 128;   // >= SincBank::kMaxTaps / 2
    int channels = 0;                 // 1 or 2 for playback
    juce::int64 frames = 0;
    double rate = 0;
    std::vector<float> chan[2];       // each frames + 2*kPad
    std::string pcmDigest, fileHash;
    juce::String sourcePath;
    const float* data (int c) const { return chan[(c < channels) ? c : 0].data() + kPad; }
    size_t bytes() const { return (chan[0].size() + chan[1].size()) * sizeof (float); }
};

enum class SampleStatus { Ok, Missing, Changed, Unreadable, Truncated, Empty, NonFinite, Unsupported, TooLarge, Damaged };
juce::String statusText (SampleStatus s);

struct Fingerprint
{
    std::string digest;        // full 64-hex DUDU-PCM-2 digest (the identity)
    std::string domain;        // I24 / I32 / F32
    juce::uint32 layout = 0;   // channel mask (WAVE_FORMAT_EXTENSIBLE or default by channel count)
    juce::int64 nonFinite = 0;
};

struct DecodeResult
{
    SampleStatus status = SampleStatus::Unreadable;
    juce::String message;
    std::shared_ptr<const SampleData> data;   // null unless status == Ok
    Fingerprint fp;
    std::string fileHash;
    bool unverified = false;                  // FLAC without MD5: truncation could not be checked
    int fileChannels = 0;
    juce::int64 frames = 0;
    double rate = 0;
};

// Decodes the whole file (bounded memory for the fingerprint passes; the playback copy is the sample itself),
// computes the file SHA-256 and the DUDU-PCM-2 digest, and rejects empty, truncated, undecodable and non-finite audio.
// Always decodes and hashes – no size/mtime shortcut (GPT-M0-10).
DecodeResult decodeSample (const juce::File& file, bool keepAudio = true, juce::int64 maxFrames = (juce::int64) 1 << 31);

// Fingerprint only (no playback copy).
DecodeResult fingerprintFile (const juce::File& file);

// Container checks done before decoding (explicit truncation rules, GPT-M0-10):
//  WAV/RF64: data chunk declares more bytes than the file holds -> Truncated.
//  AIFF/AIFC: SSND chunk or COMM frame count promises more audio than present -> Truncated.
//  FLAC: STREAMINFO MD5 of the decoded audio is verified after decoding; mismatch -> Damaged (truncated or corrupt).
//        A FLAC without an MD5 signature (all zero) cannot be verified: accepted, flagged in DecodeResult::unverified.
struct ContainerInfo
{
    enum Kind { Other, Wav, Aiff, Flac } kind = Other;
    bool truncated = false;
    juce::uint32 channelMask = 0; bool hasMask = false;
    std::array<uint8_t, 16> flacMd5 {}; bool hasFlacMd5 = false;
};
ContainerInfo inspectContainer (const juce::File& file);

// Asset resolution (spec 13 §5.3): absolute path -> path relative to the kit -> user search folders.
// A candidate is accepted only if its PCM digest matches the stored one (or none was stored yet).
struct ResolveResult
{
    SampleStatus status = SampleStatus::Missing;
    juce::File file;               // the accepted file (Ok) or the first changed candidate (Changed)
    DecodeResult decoded;
    juce::StringArray tried;
};
ResolveResult resolveSample (const SampleRef& ref, const juce::File& kitDir, const juce::Array<juce::File>& searchFolders);

// Process-wide store: identical audio (same digest) is held once, shared by all instances.
class SampleStore
{
public:
    static SampleStore& get();
    std::shared_ptr<const SampleData> intern (std::shared_ptr<const SampleData> s);
    size_t liveCount();
private:
    std::mutex m;
    std::map<std::string, std::weak_ptr<const SampleData>> byDigest;
};

juce::AudioFormatManager& formatManager();   // WAV, AIFF, FLAC
} // namespace sd
