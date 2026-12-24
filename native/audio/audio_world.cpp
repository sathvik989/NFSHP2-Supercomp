// Native in-game audio, step S4 (NATIVE_AUDIO/world_music_frontend.md section 9): the game thread's side of the music - the
// jukebox's choice read each frame (read only) and the tune loaded from the disc on a thread of its own, for our streamer
// (native/rust_assets src/audio_world.rs). Runs only with the engine on (NFS_AUDIO_NATIVE=1); writes nothing the game sees.

#include "native_audio.hpp"

#include "ps2/disc.hpp"
#include "ps2/memory.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#if defined(NFS_RUST_ASSETS_BUILT)
extern "C" {
void nfs_audio_music_tune(std::uint32_t kind, std::uint64_t gen, std::uint32_t size, std::uint32_t voice, const char *name);
void nfs_audio_music_voice(std::uint32_t kind, std::uint32_t voice);
void nfs_audio_music_fill(std::uint32_t kind, std::uint64_t gen, std::uint32_t chunk, const std::uint8_t *data, std::size_t len);
}
#endif

namespace native::audio_world {

namespace {

// bJukebox.c (the release; beta in brackets): cJukeboxPlayer Jukebox 0x003115D0 (0x00308CE0), its m_pPlayingSample (bSampleStream *)
// +0x2270, m_StatePlay +0x2274 (2 playing, 4 done, 5 / 6 fading), m_nCurTuneNum +0x2288, m_pFile +0x2248 (bFile *); the cartridge's
// tune names: m_pTune[128] +0x48 (tJukeboxTune *, its name a char * at +0). bSample: m_pVoice +0x0C (bVoice *: its id, the chip
// voice core * 24 + index, a u16 at +0 [G: read below and checked against the key-on]), m_Offset +0x10, m_Size +0x14 (bSample::Play
// (name, offset, size): the tune's Offset + 0x30, past its VAGp header), m_Name +0x38 (the file's name)
constexpr std::uint32_t kJukebox = 0x003115D0u;
constexpr std::uint32_t kPlaying = 0x2270u, kState = 0x2274u, kTune = 0x2288u;
constexpr std::uint32_t kSampleVoice = 0x0Cu, kSampleOffset = 0x10u, kSampleSize = 0x14u, kSampleName = 0x38u;
constexpr std::uint32_t kChunk = 0x10000u;  // a stereo chunk: 0x8000 bytes left, 0x8000 right
// MoviePlayer TheMoviePlayer 0x002FB308 (0x002F2B88): bAudio +0x14, pFile +0x1C (bFile *: Filename[] at +0x08), pSample +0x7C
// (bSampleStream *; the beta's +0x78) - its sound: a "_MOVIE" stream whose blocks the game hands STREAM from the AVI's '01wb' chunks
// (MoviePlayer::AudioCallback -> RingBuffer::GetAudio)
constexpr std::uint32_t kMovie = 0x002FB308u, kMovieAudio = 0x14u, kMovieFile = 0x1Cu, kMovieSample = 0x7Cu;

std::uint32_t string_hash(const std::string &s) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (unsigned char c : s) h = h * 33u + c;
    return h;
}

// a file of ZZDATA.BIN: its first byte on the disc (sector * 2048) and size; {0, 0}: not there
std::pair<std::uint64_t, std::uint32_t> locate(std::string path) {
    static const auto dir = [] {
        std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> m;
        const auto zdir = ps2::disc::find("NFSHP2/ZDIR.BIN"), zz = ps2::disc::find("NFSHP2/ZZDATA.BIN");
        if (!zdir || !zz) return std::make_pair(std::uint32_t{0}, m);
        std::vector<std::uint8_t> d((zdir->size + ps2::disc::kSector - 1) / ps2::disc::kSector * ps2::disc::kSector);
        if (!ps2::disc::read(zdir->sector, static_cast<std::uint32_t>(d.size() / ps2::disc::kSector), d.data())) return std::make_pair(std::uint32_t{0}, m);
        for (std::size_t at = 0; at + 12 <= zdir->size; at += 12) {
            std::uint32_t h, s, n;
            std::memcpy(&h, &d[at], 4), std::memcpy(&s, &d[at + 4], 4), std::memcpy(&n, &d[at + 8], 4);
            m.emplace(h, std::make_pair(s, n));
        }
        return std::make_pair(zz->sector, m);
    }();
    for (char &c : path) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const auto it = dir.second.find(string_hash(path));
    if (it == dir.second.end()) return {0, 0};
    return {(static_cast<std::uint64_t>(dir.first) + it->second.first) * ps2::disc::kSector, it->second.second};
}

std::string ldstr(std::uint32_t a, std::uint32_t max) {
    std::string s;
    for (std::uint32_t i = 0; i < max; ++i) {
        const char c = static_cast<char>(ps2::ld8(a + i));
        if (!c) break;
        s += c;
    }
    return s;
}

std::atomic<std::uint64_t> g_gen[2]{};

// the bytes from `at` (a byte of the disc), `len` long
bool read_bytes(std::uint64_t at, std::uint32_t len, std::vector<std::uint8_t> &buf, std::size_t &skip) {
    const std::uint64_t s0 = at / ps2::disc::kSector, s1 = (at + len + ps2::disc::kSector - 1) / ps2::disc::kSector;
    buf.resize(static_cast<std::size_t>(s1 - s0) * ps2::disc::kSector);
    skip = static_cast<std::size_t>(at - s0 * ps2::disc::kSector);
    if (ps2::disc::read(static_cast<std::uint32_t>(s0), static_cast<std::uint32_t>(s1 - s0), buf.data())) return true;
    std::fprintf(stderr, "[audio] music: the disc read at sector %llu failed\n", static_cast<unsigned long long>(s0));
    return false;
}

// the movie loader: the AVI at `first` (a byte of the disc), `size` long, read in pieces; its '01wb' chunks' bytes one after the
// other handed on in stereo chunks (RIFF / LIST walked into, everything else skipped)
void load_movie(std::uint64_t gen, std::uint64_t first, std::uint32_t size) {
#if defined(NFS_RUST_ASSETS_BUILT)
    std::vector<std::uint8_t> file, piece, audio;
    std::uint32_t pos = 0, sent = 0;
    const auto rd32 = [&](std::uint32_t at) { std::uint32_t v; std::memcpy(&v, &file[at], 4); return v; };
    while (file.size() < size) {
        if (g_gen[1].load() != gen) return;
        const std::uint32_t len = std::min<std::uint32_t>(0x100000u, size - static_cast<std::uint32_t>(file.size()));
        std::size_t skip;
        if (!read_bytes(first + file.size(), len, piece, skip)) return;
        file.insert(file.end(), piece.begin() + static_cast<std::ptrdiff_t>(skip), piece.begin() + static_cast<std::ptrdiff_t>(skip + len));
        while (pos + 12 <= file.size()) {
            const std::uint32_t id = rd32(pos), n = rd32(pos + 4);
            if (id == 0x46464952u || id == 0x5453494Cu) {  // RIFF / LIST: into it
                pos += 12;
                continue;
            }
            if (pos + 8 + n > file.size()) break;
            if (id == 0x62773130u) audio.insert(audio.end(), file.begin() + pos + 8, file.begin() + pos + 8 + n);  // "01wb"
            pos += 8 + n + (n & 1u);
        }
        while (audio.size() >= static_cast<std::size_t>(sent + 1) * kChunk) nfs_audio_music_fill(1, gen, sent, audio.data() + static_cast<std::size_t>(sent) * kChunk, kChunk), ++sent;
    }
    if (audio.size() > static_cast<std::size_t>(sent) * kChunk) nfs_audio_music_fill(1, gen, sent, audio.data() + static_cast<std::size_t>(sent) * kChunk, audio.size() - static_cast<std::size_t>(sent) * kChunk);
    std::fprintf(stderr, "[audio] movie: %zu bytes of sound in the AVI\n", audio.size());
#else
    (void)gen, (void)first, (void)size;
#endif
}

// the loader: tune `gen`'s bytes from `first` (a byte of the disc), `size` long, in chunks, the first ones first
void load(std::uint64_t gen, std::uint64_t first, std::uint32_t size) {
#if defined(NFS_RUST_ASSETS_BUILT)
    std::vector<std::uint8_t> buf;
    for (std::uint32_t c = 0; static_cast<std::uint64_t>(c) * kChunk < size; ++c) {
        if (g_gen[0].load() != gen) return;  // another tune chosen meanwhile
        const std::uint64_t at = first + static_cast<std::uint64_t>(c) * kChunk;
        const std::uint32_t len = std::min<std::uint32_t>(kChunk, size - c * kChunk);
        const std::uint64_t s0 = at / ps2::disc::kSector, s1 = (at + len + ps2::disc::kSector - 1) / ps2::disc::kSector;
        buf.resize(static_cast<std::size_t>(s1 - s0) * ps2::disc::kSector);
        if (!ps2::disc::read(static_cast<std::uint32_t>(s0), static_cast<std::uint32_t>(s1 - s0), buf.data())) {
            std::fprintf(stderr, "[audio] music: the disc read at sector %llu failed\n", static_cast<unsigned long long>(s0));
            return;
        }
        nfs_audio_music_fill(0, gen, c, buf.data() + (at - s0 * ps2::disc::kSector), len);
    }
#else
    (void)gen, (void)first, (void)size;
#endif
}

}  // namespace

// the stream voice of a bSample (its bVoice's id), 0xFFFFFFFF: none
std::uint32_t voice_of(std::uint32_t sample) {
    if (!sample || sample >= 0x08000000u) return 0xFFFFFFFFu;
    const std::uint32_t bvoice = ps2::ld32(sample + kSampleVoice);
    return bvoice && bvoice < 0x08000000u ? ps2::ld16(bvoice) : 0xFFFFFFFFu;
}

void movie_frame() {
#if defined(NFS_RUST_ASSETS_BUILT)
    const bool audio = ps2::ld32(kMovie + kMovieAudio) != 0;
    const std::uint32_t file = ps2::ld32(kMovie + kMovieFile), sample = ps2::ld32(kMovie + kMovieSample);
    static std::string last;
    static std::uint32_t last_voice = 0xFFFFFFFEu;
    if (!audio || !file || file >= 0x08000000u) return;
    std::string name = ldstr(file + 8, 100);
    if (const auto c = name.find(':'); c != std::string::npos) name = name.substr(c + 1);
    while (!name.empty() && (name[0] == '\\' || name[0] == '/')) name.erase(0, 1);
    for (char &ch : name) ch = ch == '/' ? '\\' : ch;
    const std::uint32_t voice = voice_of(sample);
    if (name != last) {
        last = name;
        const auto [first, total] = locate(name);
        if (!total) {
            std::fprintf(stderr, "[audio] movie %s: not found on the disc - left to the chip\n", name.c_str());
            return;
        }
        const std::uint64_t gen = ++g_gen[1];
        nfs_audio_music_tune(1, gen, 0x7FFFFFFFu, voice, name.c_str());  // (its sound's size is known once the AVI is read: up to there)
        std::fprintf(stderr, "[audio] movie: %s (%u bytes), stream voice %u: loading our copy of its sound\n", name.c_str(), total, voice);
        std::thread(load_movie, gen, first, total).detach();
        last_voice = voice;
        return;
    }
    if (voice != last_voice) last_voice = voice, nfs_audio_music_voice(1, voice);
#endif
}

void frame() {
#if defined(NFS_RUST_ASSETS_BUILT)
    movie_frame();
    const std::uint32_t sample = ps2::ld32(kJukebox + kPlaying);
    const std::uint32_t state = ps2::ld32(kJukebox + kState);
    if (!sample || sample >= 0x08000000u) return;
    const std::uint32_t voice = voice_of(sample);
    const std::uint32_t offset = ps2::ld32(sample + kSampleOffset), size = ps2::ld32(sample + kSampleSize), tune = ps2::ld32(kJukebox + kTune);
    const std::string file = ldstr(sample + kSampleName, 32);
    static std::uint32_t last_offset = 0, last_size = 0, last_voice = 0xFFFFFFFEu;
    static std::string last_file;
    if (state == 2 && size && (offset != last_offset || size != last_size || file != last_file)) {
        last_offset = offset, last_size = size, last_file = file;
        auto [first, total] = locate(file);
        if (!total) std::tie(first, total) = locate("SOUND\\JUKEBOXM.JBC");
        if (!total || offset >= total) {
            std::fprintf(stderr, "[audio] music: tune %u in %s at 0x%X: not found on the disc - left to the chip\n", tune, file.c_str(), offset);
            return;
        }
        const std::uint32_t len = std::min(size - std::min(size, 0x30u), total - offset);  // (m_Size counts the 0x30-byte header the offset skips)
        const std::uint64_t gen = ++g_gen[0];
        // the tune's name from the cartridge (m_pTune[tune] -> its name)
        std::string name = std::to_string(tune);
        if (tune < 128) {
            const std::uint32_t t = ps2::ld32(kJukebox + 0x48 + tune * 4);
            if (t && t < 0x08000000u) {
                const std::uint32_t np = ps2::ld32(t);
                if (np && np < 0x08000000u) name = std::to_string(tune) + " " + ldstr(np, 96);
            }
        }
        nfs_audio_music_tune(0, gen, len, voice, name.c_str());
        std::fprintf(stderr, "[audio] music: tune %s, %u bytes from 0x%X of %s, stream voice %u: loading our copy\n", name.c_str(), len, offset, file.c_str(), voice);
        std::thread(load, gen, first + offset, len).detach();
        last_voice = voice;
        return;
    }
    if (voice != last_voice) last_voice = voice, nfs_audio_music_voice(0, voice);
#endif
}

}  // namespace native::audio_world
