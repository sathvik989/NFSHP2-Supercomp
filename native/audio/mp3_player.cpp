// The MP3 player (the lead, 2026-12-22: "make an MP3 player which will play user's own songs placed in an MP3 folder. With the
// Dpad down key playing the next song, and long press dpad down to switch from game's music ... to the mp3 folder's music files.
// The order for the MP3 folder would be by name"). Modern mode only. "game music each start"
// (the lead, 2026-12-22) is so until a song is set; the songs' Play Status is kept between starts (GitHub issue 2, 2026-12-28).
// - The songs: <data root>/MP3/*.mp3 (native::paths::data: beside the game as installed), by name (case ignored); each one's title,
//   artist, album from its ID3v2 (2.2 / 2.3 / 2.4) or ID3v1 tag, else the file's name. Decoded whole on a thread of their own
//   (minimp3, native/third_party/minimp3, CC0) and resampled to the output's 48 kHz (a 32-tap windowed sinc), then handed to the
//   mixer (rust_assets/src/mp3.rs), which plays them in the jukebox's two stream voices: the game's own tune keeps streaming
//   under it, so its volume, pause and the race's delayed start apply to the song as they do to the game's music.
// - Which music: each song's Play Status (the EA TRAX page's "MP3 Player" type, settings_menu.cpp: none until set; kept in the saves' folder, mp3_player.txt) - menus
//   and races each start with the player's songs when any song is set for them, else with the game's. In a race (not paused)
//   D-pad down plays the next song of the music that is on (the game's: cJukeboxPlayer::Advance, its own order), held 0.6 s it
//   switches between the two (with no song set for races: all the songs, in name order).
// - The song splash (tNewSongMonitor, menus and races): while a song of ours plays, GetCurrentTrack answers 1000 + its own
//   number and GetTrackName / Artist / Label (current track) its title / artist / album, so the game's splash shows each change.

#include "mp3_player.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "paths.hpp"
#include "save_file.hpp"
#include "tuning_panel.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/os.hpp"
#include "ps2/rt_stats.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "../third_party/minimp3/minimp3.h"

#if defined(NFS_RUST_ASSETS_BUILT)
extern "C" {
void nfs_mp3_song(std::uint64_t gen, const std::int16_t *pcm, std::size_t frames);
void nfs_mp3_active(bool on);
void nfs_mp3_voice(std::uint32_t voice);
void nfs_mp3_hold(bool on);
void nfs_mp3_status(std::uint64_t *out);
}
#endif

namespace native::mp3_player {
namespace {

// the release's cJukeboxPlayer Jukebox and its m_pPlayingSample (bSampleStream *) +0x2270; a bSample's m_pVoice +0x0C (bVoice: its
// id, core * 24 + index, a u16 at +0) - as audio_world.cpp reads them
constexpr std::uint32_t kJukebox = 0x003115D0u, kPlaying = 0x2270u, kState = 0x2274u, kSampleVoice = 0x0Cu, kSamplePaused = 0x80u;  // (m_StatePlay: 0 stopped, 2 playing, 4 done; bSample m_Paused)
// the splash's three strings (guest memory, 0x100 each)
constexpr std::uint32_t kTexts = native::modern_memory::kReserve + 0x61000u;
constexpr std::uint32_t kTrackBase = 1000;  // GetCurrentTrack's answer for our songs: 1000 + the song's number
constexpr std::uint16_t kDown = 1u << 6;
constexpr double kHold = 0.6;  // seconds: held this long, D-pad down switches the music

bool g_scanned = false;
std::vector<Song> g_songs;
std::mutex g_load;                      // the song handed to the mixer
std::atomic<std::uint64_t> g_gen{0};    // the song chosen last
std::atomic<std::uint64_t> g_ready{0};  // the song whose samples the mixer has
int g_current = -1;                     // its index
bool g_active = false;                  // a song of ours is the music now
bool g_mp3[2] = {false, false};         // the music chosen: menus, races
int g_context = -1;                     // 0 menus, 1 a race
std::uint64_t g_page_frame = 0;         // the EA TRAX page's last tick
bool g_on_page = false;
int g_preview = -1;                     // the song the page's MP3 Player type previews
bool g_restart = false;                 // the game's music was stopped (or a race / the page began or ended): the next song when it plays again

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// a code point as the game's fonts can show it (ASCII; the accented Latin letters without their accents)
void put_char(std::string &out, std::uint32_t cp) {
    if (cp == 0) return;
    if (cp < 0x80) {
        if (cp >= 0x20) out += static_cast<char>(cp);
        return;
    }
    static const char *const kLatin = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    if (cp >= 0xC0 && cp <= 0xFF) out += kLatin[cp - 0xC0];
    else if (cp == 0x2018 || cp == 0x2019) out += '\'';
    else if (cp == 0x201C || cp == 0x201D) out += '"';
    else if (cp == 0x2013 || cp == 0x2014) out += '-';
    else out += '?';
}

// an ID3 text frame's bytes (its encoding byte first) as text
std::string id3_text(const std::uint8_t *p, std::size_t n) {
    if (n < 1) return {};
    const std::uint8_t enc = p[0];
    std::string out;
    ++p, --n;
    if (enc == 1 || enc == 2) {  // UTF-16 (with a byte order mark) / UTF-16BE
        bool be = enc == 2;
        std::size_t i = 0;
        if (enc == 1 && n >= 2) {
            be = p[0] == 0xFE && p[1] == 0xFF;
            if ((p[0] == 0xFE && p[1] == 0xFF) || (p[0] == 0xFF && p[1] == 0xFE)) i = 2;
        }
        for (; i + 1 < n; i += 2) {
            std::uint32_t u = be ? (p[i] << 8 | p[i + 1]) : (p[i + 1] << 8 | p[i]);
            if (u == 0) break;
            if (u >= 0xD800 && u < 0xDC00 && i + 3 < n) {
                const std::uint32_t lo = be ? (p[i + 2] << 8 | p[i + 3]) : (p[i + 3] << 8 | p[i + 2]);
                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00), i += 2;
            }
            put_char(out, u);
        }
    } else if (enc == 3) {  // UTF-8
        for (std::size_t i = 0; i < n && p[i];) {
            std::uint32_t c = p[i], len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            if (len > 1) c &= 0x3F >> (len - 1);
            for (std::uint32_t k = 1; k < len && i + k < n; ++k) c = c << 6 | (p[i + k] & 0x3F);
            put_char(out, c), i += len;
        }
    } else {  // ISO-8859-1
        for (std::size_t i = 0; i < n && p[i]; ++i) put_char(out, p[i]);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::uint32_t syncsafe(const std::uint8_t *p) { return (p[0] & 0x7Fu) << 21 | (p[1] & 0x7Fu) << 14 | (p[2] & 0x7Fu) << 7 | (p[3] & 0x7Fu); }

// the file's ID3v2 tag's size (0: none)
std::size_t id3v2_size(const std::vector<std::uint8_t> &d) {
    if (d.size() < 10 || std::memcmp(d.data(), "ID3", 3) != 0) return 0;
    return 10 + syncsafe(&d[6]) + ((d[5] & 0x10) ? 10 : 0);
}

void read_tags(const std::vector<std::uint8_t> &d, Song &s) {
    if (const std::size_t end = std::min(id3v2_size(d), d.size()); end) {
        const int ver = d[3];
        std::size_t at = 10;
        if (d[5] & 0x40) at += ver == 4 ? syncsafe(&d[10]) : (d[10] << 24 | d[11] << 16 | d[12] << 8 | d[13]) + 4;  // (an extended header)
        const std::size_t head = ver == 2 ? 6 : 10;
        while (at + head <= end && d[at]) {
            std::string id(reinterpret_cast<const char *>(&d[at]), ver == 2 ? 3 : 4);
            const std::size_t size = ver == 2 ? (d[at + 3] << 16 | d[at + 4] << 8 | d[at + 5])
                                     : ver == 4 ? syncsafe(&d[at + 4])
                                                : static_cast<std::size_t>(d[at + 4]) << 24 | d[at + 5] << 16 | d[at + 6] << 8 | d[at + 7];
            if (size == 0 || at + head + size > end) break;
            const std::uint8_t *p = &d[at + head];
            if (id == "TIT2" || id == "TT2") s.title = id3_text(p, size);
            else if (id == "TPE1" || id == "TP1") s.artist = id3_text(p, size);
            else if (id == "TALB" || id == "TAL") s.album = id3_text(p, size);
            else if (id == "TCON" || id == "TCO") s.genre = id3_text(p, size);
            at += head + size;
        }
    }
    if (d.size() >= 128 && std::memcmp(&d[d.size() - 128], "TAG", 3) == 0) {  // ID3v1: what v2 did not say
        std::string t, a, al;
        const std::uint8_t *v1 = &d[d.size() - 128];
        for (std::size_t i = 3; i < 33 && v1[i]; ++i) put_char(t, v1[i]);
        for (std::size_t i = 33; i < 63 && v1[i]; ++i) put_char(a, v1[i]);
        for (std::size_t i = 63; i < 93 && v1[i]; ++i) put_char(al, v1[i]);
        const auto trim = [](std::string &x) { while (!x.empty() && x.back() == ' ') x.pop_back(); };
        trim(t), trim(a), trim(al);
        if (s.title.empty()) s.title = t;
        if (s.artist.empty()) s.artist = a;
        if (s.album.empty()) s.album = al;
    }
    if (s.genre.size() > 2 && s.genre[0] == '(' && std::isdigit(static_cast<unsigned char>(s.genre[1]))) s.genre.clear();  // (a numbered ID3v1 genre: not shown)
}

std::vector<std::uint8_t> read_file(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(f), {});
}

// --- the statuses kept between starts: <the saves' folder>/mp3_player.txt, a line a song: its status, a space, the file's name (so it
// is this PC's, as the MP3 folder is, not a save slot's). A song taken out of the folder keeps its line: its status is back with it.
// A replay neither reads nor writes it.
std::map<std::string, int> g_kept;

std::string kept_file() { return ps2::g_options.replay_path.empty() ? native::save_file::folder_path() + "/mp3_player.txt" : std::string(); }
std::string file_name(const Song &s) { return ps2::os::utf8(std::filesystem::path(s.path).filename()); }

void read_kept() {
    static bool read = false;
    if (std::exchange(read, true)) return;
    const std::string path = kept_file();
    if (path.empty()) return;
    std::ifstream f(path);
    for (std::string line; std::getline(f, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 2 && line[0] >= '1' && line[0] <= '5' && line[1] == ' ') g_kept[line.substr(2)] = line[0] - '0';
    }
    if (!g_kept.empty()) std::fprintf(stderr, "[mp3] %s: the Play Status of %zu songs\n", path.c_str(), g_kept.size());
}

void write_kept() {
    const std::string path = kept_file();
    if (path.empty()) return;
    const std::string part = path + ".part";
    std::FILE *f = std::fopen(part.c_str(), "w");
    bool ok = f != nullptr;
    if (f) {
        std::fprintf(f, "# the MP3 player's songs, their Play Status: 1 races, 2 Hot Pursuit, 3 menus, 4 menus and races, 5 everywhere\n");
        for (const auto &[name, status] : g_kept) std::fprintf(f, "%d %s\n", status, name.c_str());
        ok = std::ferror(f) == 0;
        ok = std::fclose(f) == 0 && ok && ps2::os::replace_file(part, path);
    }
    static bool told = false;  // (once: a folder that cannot be written fails at every press)
    if (!ok && !std::exchange(told, true)) std::fprintf(stderr, "[mp3] %s NOT written: the songs' Play Status is for this run only\n", path.c_str());
}

void scan() {
    read_kept();
    g_songs.clear(), g_scanned = true;
    std::error_code ec;
    // (2026-12-23, the lead: the installed game's folder holds an MP3 folder like any PC game's) MP3/ in the folder the game runs
    // in (the installed game's own), else the data root's
    const std::filesystem::path dir = std::filesystem::is_directory("MP3", ec) ? std::filesystem::path("MP3") : std::filesystem::path(native::paths::data("MP3"));
    if (!std::filesystem::is_directory(dir, ec)) {
        std::fprintf(stderr, "[mp3] no MP3 folder (%s): no songs of the player's\n", dir.string().c_str());
        return;
    }
    std::vector<std::filesystem::path> files;
    for (const auto &e : std::filesystem::directory_iterator(dir, ec))
        if (e.is_regular_file() && lower(e.path().extension().string()) == ".mp3") files.push_back(e.path());
    std::sort(files.begin(), files.end(), [](const auto &a, const auto &b) { return lower(a.filename().string()) < lower(b.filename().string()); });
    for (const auto &p : files) {
        Song s;
        s.path = p.string();
        // (the tags: the file's first 256 KB and its last 128 bytes)
        std::ifstream f(p, std::ios::binary);
        std::vector<std::uint8_t> head(256 * 1024);
        f.read(reinterpret_cast<char *>(head.data()), static_cast<std::streamsize>(head.size()));
        head.resize(static_cast<std::size_t>(f.gcount()));
        if (id3v2_size(head) > head.size()) {  // (a bigger tag: a cover picture) read it whole
            head.resize(id3v2_size(head));
            f.clear(), f.seekg(0);
            f.read(reinterpret_cast<char *>(head.data()), static_cast<std::streamsize>(head.size()));
        }
        std::vector<std::uint8_t> tail(128);
        f.clear(), f.seekg(-128, std::ios::end);
        if (f.read(reinterpret_cast<char *>(tail.data()), 128)) head.insert(head.end(), tail.begin(), tail.end());
        read_tags(head, s);
        if (const auto it = g_kept.find(file_name(s)); it != g_kept.end()) s.status = it->second;
        if (s.title.empty()) {
            std::string name = p.stem().string(), clean;
            for (unsigned char ch : name) put_char(clean, ch);  // (the name's bytes: UTF-8 on most systems shows as '?' past ASCII)
            s.title = clean;
        }
        g_songs.push_back(s);
    }
    std::fprintf(stderr, "[mp3] %zu songs in %s\n", g_songs.size(), dir.string().c_str());
    for (std::size_t i = 0; i < g_songs.size(); ++i)
        std::fprintf(stderr, "[mp3]   %zu: %s / %s / %s\n", i + 1, g_songs[i].title.c_str(), g_songs[i].artist.c_str(), g_songs[i].album.c_str());
}

// --- decoding -------------------------------------------------------------------------------------------------------------

// `in` (stereo, interleaved, `hz`) at 48 kHz: a 32-tap windowed sinc (Blackman), its cut-off below the lower rate's Nyquist
std::vector<std::int16_t> resample(const std::vector<float> &in, int hz) {
    const std::size_t frames = in.size() / 2;
    std::vector<std::int16_t> out;
    if (hz == 48000) {
        out.resize(in.size());
        for (std::size_t i = 0; i < in.size(); ++i) out[i] = static_cast<std::int16_t>(std::clamp(std::lround(in[i]), -32768L, 32767L));
        return out;
    }
    constexpr int kTaps = 32, kPhases = 512;
    const double step = static_cast<double>(hz) / 48000.0, cut = std::min(1.0, 48000.0 / hz) * 0.97;
    static std::vector<float> table;
    static double table_cut = -1;
    if (table_cut != cut) {
        table.assign(static_cast<std::size_t>(kPhases) * kTaps, 0.0f);
        for (int ph = 0; ph < kPhases; ++ph) {
            double sum = 0;
            for (int t = 0; t < kTaps; ++t) {
                const double x = (t - kTaps / 2 + 1) - static_cast<double>(ph) / kPhases;
                const double s = x == 0 ? 1.0 : std::sin(M_PI * x * cut) / (M_PI * x * cut);
                const double w = 0.42 + 0.5 * std::cos(M_PI * x / (kTaps / 2)) + 0.08 * std::cos(2 * M_PI * x / (kTaps / 2));
                table[static_cast<std::size_t>(ph) * kTaps + t] = static_cast<float>(s * std::max(0.0, w)), sum += s * std::max(0.0, w);
            }
            for (int t = 0; t < kTaps; ++t) table[static_cast<std::size_t>(ph) * kTaps + t] /= static_cast<float>(sum);
        }
        table_cut = cut;
    }
    const std::size_t n = static_cast<std::size_t>(static_cast<double>(frames) / step);
    out.resize(n * 2);
    for (std::size_t o = 0; o < n; ++o) {
        const double pos = o * step;
        const std::int64_t base = static_cast<std::int64_t>(pos);
        const int ph = static_cast<int>((pos - static_cast<double>(base)) * kPhases);
        const float *k = &table[static_cast<std::size_t>(ph) * kTaps];
        float l = 0, r = 0;
        for (int t = 0; t < kTaps; ++t) {
            const std::int64_t i = base + t - kTaps / 2 + 1;
            if (i < 0 || i >= static_cast<std::int64_t>(frames)) continue;
            l += in[static_cast<std::size_t>(i) * 2] * k[t], r += in[static_cast<std::size_t>(i) * 2 + 1] * k[t];
        }
        out[o * 2] = static_cast<std::int16_t>(std::clamp(std::lround(l), -32768L, 32767L));
        out[o * 2 + 1] = static_cast<std::int16_t>(std::clamp(std::lround(r), -32768L, 32767L));
    }
    return out;
}

void load(std::uint64_t gen, std::string path) {
#if defined(NFS_RUST_ASSETS_BUILT)
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<std::uint8_t> d = read_file(path);
    static mp3dec_t dec;  // (one loader at a time: g_load)
    std::lock_guard lock(g_load);
    if (g_gen.load() != gen) return;
    mp3dec_init(&dec);
    std::vector<float> pcm;
    std::size_t at = std::min(id3v2_size(d), d.size());
    int hz = 0;
    mp3d_sample_t frame[MINIMP3_MAX_SAMPLES_PER_FRAME];
    while (at < d.size()) {
        if (g_gen.load() != gen) return;  // (another song chosen meanwhile)
        mp3dec_frame_info_t info;
        const int samples = mp3dec_decode_frame(&dec, d.data() + at, static_cast<int>(std::min<std::size_t>(d.size() - at, 1u << 20)), frame, &info);
        if (info.frame_bytes == 0) break;
        at += static_cast<std::size_t>(info.frame_bytes);
        if (samples <= 0) continue;
        if (!hz) hz = info.hz;
        if (info.hz != hz) continue;  // (a stray frame at another rate)
        for (int i = 0; i < samples; ++i) {
            const float l = frame[i * info.channels], r = info.channels > 1 ? frame[i * info.channels + 1] : l;
            pcm.push_back(l), pcm.push_back(r);
        }
    }
    if (!hz || pcm.empty()) {
        std::fprintf(stderr, "[mp3] %s: no MP3 sound in it\n", path.c_str());
        nfs_mp3_song(gen, nullptr, 0);
        g_ready = gen;
        return;
    }
    const std::vector<std::int16_t> out = resample(pcm, hz);
    if (g_gen.load() != gen) return;
    nfs_mp3_song(gen, out.data(), out.size() / 2);
    g_ready = gen;
    if (const char *dir = std::getenv("NFS_MP3_DEBUG"); dir && *dir == '/') {  // (testing: the samples handed to the mixer, raw 48 kHz stereo)
        std::ofstream f(std::string(dir) + "/song" + std::to_string(gen) + ".raw", std::ios::binary);
        f.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size() * 2));
    }
    std::fprintf(stderr, "[mp3] %s: %.1f s at %d Hz, ready in %.0f ms\n", path.c_str(), static_cast<double>(pcm.size() / 2) / hz, hz,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
#else
    (void)gen, (void)path;
#endif
}

// --- choosing --------------------------------------------------------------------------------------------------------------

void put(std::uint32_t at, const std::string &s) {
    const std::size_t n = std::min<std::size_t>(s.size(), 0xFF);
    for (std::size_t i = 0; i < 0x100; ++i) ps2::st8(at + static_cast<std::uint32_t>(i), i < n ? static_cast<std::uint8_t>(s[i]) : 0);
}

// the music's mode as the game's SetSelection has it: 0 the menus, 1 a race without police, 2 Hot Pursuit (TheRaceParameters.nMaxCops
// +0x25C over 0)
int mode(int context) { return context == 0 ? 0 : static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters + 0x25Cu)) > 0 ? 2 : 1; }
// a song's Play Status as the game's PlayListTable reads a tune's (beta 0x002AE0C0): 0 none, 1 races, 2 Hot Pursuit, 3 the menus,
// 4 the menus and races, 5 everywhere
bool allows(const Song &s, int context) {
    static constexpr bool kTable[6][3] = {{false, false, false}, {false, true, false}, {false, false, true}, {true, false, false}, {true, true, false}, {true, true, true}};
    return kTable[std::clamp(s.status, 0, 5)][mode(context)];
}

// the songs this music may play now: those set for the context, or (none set) every song
std::vector<int> candidates(int context) {
    std::vector<int> set, all;
    for (std::size_t i = 0; i < g_songs.size(); ++i) {
        all.push_back(static_cast<int>(i));
        if (allows(g_songs[i], context)) set.push_back(static_cast<int>(i));
    }
    return set.empty() ? all : set;
}

void start(int index) {
#if defined(NFS_RUST_ASSETS_BUILT)
    const Song &s = g_songs[static_cast<std::size_t>(index)];
    g_current = index;
    const std::uint64_t gen = ++g_gen;
    put(kTexts, s.title), put(kTexts + 0x100u, s.artist), put(kTexts + 0x200u, s.album);
    nfs_mp3_song(gen, nullptr, 0);  // (silence until it is decoded)
    std::fprintf(stderr, "[mp3] playing %d: %s - %s\n", index + 1, s.artist.c_str(), s.title.c_str());
    std::thread(load, gen, s.path).detach();
#else
    (void)index;
#endif
}

// the next song of the context's (after the one playing, in name order; around at the end)
void next(int context) {
    const std::vector<int> c = candidates(context);
    if (c.empty()) return;
    const auto it = std::upper_bound(c.begin(), c.end(), g_current);
    start(it == c.end() ? c.front() : *it);
}

std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        int r = 4;
        for (std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        ps2::call(c, fn, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}

bool paused() {
    const std::uint32_t menu = ps2::ld32(game::pPauseMenu);
    return menu && ps2::ld32(menu) != 0;  // (PauseMenu::State: ePAUSE_NOT_PAUSED 0)
}

std::uint32_t jukebox_voice() {
    const std::uint32_t sample = ps2::ld32(kJukebox + kPlaying);
    if (!sample || sample >= 0x08000000u) return 0xFFFFFFFFu;
    const std::uint32_t bvoice = ps2::ld32(sample + kSampleVoice);
    return bvoice && bvoice < 0x08000000u ? ps2::ld16(bvoice) : 0xFFFFFFFFu;
}

std::uint32_t name_hash(const char *s) {  // bStringHash
    std::uint32_t h = 0xFFFFFFFFu;
    for (; *s; ++s) h = h * 33u + static_cast<unsigned char>(*s);
    return h;
}

// the song splash's orange line (screen CHYRON, menus and races alike: RECORD_TITLE "EA GAMES  TRAX" and its RECORD_TITLE_TM):
// "MP3 Player" while a song of ours plays (the lead: "the orange EA Trax will be replaced by MP3 Player"), the game's words else;
// set again whenever the screen is made anew
void splash_label(ps2::Cpu &c) {
    static const std::uint32_t kChyron = name_hash("CHYRON"), kTitle = name_hash("RECORD_TITLE"), kTm = name_hash("RECORD_TITLE_TM");
    static std::uint32_t told_screen = 0;
    static int told = -1;
    const std::uint32_t screen = call(c, game::FindFlailerScreen, {kChyron});
    const int want = g_active ? 1 : 0;
    if (!screen || (screen == told_screen && want == told)) return;
    told_screen = screen, told = want;
    put(kTexts + 0x300u, "%s"), put(kTexts + 0x400u, want ? "MP3 Player" : "EA GAMES  TRAX");
    call(c, game::FlailerPrintf, {kChyron, kTitle, kTexts + 0x300u, kTexts + 0x400u});
    call(c, game::FlailerSetVisibility, {kChyron, kTm, want ? 0u : 1u});
}

}  // namespace

std::vector<Song> &songs(bool rescan) {
    if (!g_scanned || rescan) scan();
    return g_songs;
}

void set_status(std::size_t song, int status) {
    if (song >= g_songs.size()) return;
    Song &s = g_songs[song];
    s.status = std::clamp(status, 0, 5);
    if (s.status) g_kept[file_name(s)] = s.status;
    else g_kept.erase(file_name(s));
    write_kept();
}

int playing() { return g_active ? g_current : -1; }

void tick(ps2::Cpu &c) {
#if defined(NFS_RUST_ASSETS_BUILT)
    if (!native::modern_mode::on()) return;
    songs();
    const int context = ps2::in_race() ? 1 : 0;
    // the EA TRAX page (settings_menu.cpp marks it each of its ticks): the game's previews are heard there, ours only on its MP3
    // Player type (preview); leaving it the menus' music starts anew, as the game's Start does when the page closes
    const bool page = g_page_frame && ps2::frame_count() - g_page_frame <= 6;
    const bool left_page = g_on_page && !page;
    g_on_page = page;
    if (left_page) g_preview = -1;
    // the menus' music as the songs' statuses say, at once (the EA TRAX page changes them); a race's when it starts (D-pad down holds then)
    // (testing) NFS_MP3_START=races / menus / both: that music as the player's songs
    static const std::string start_with = [] { const char *e = std::getenv("NFS_MP3_START"); return std::string(e ? e : ""); }();
    if (context == 0) g_mp3[0] = std::any_of(g_songs.begin(), g_songs.end(), [&](const Song &s) { return allows(s, 0); });
    const bool new_context = context != g_context;
    if (new_context) {
        g_context = context;
        g_mp3[context] = std::any_of(g_songs.begin(), g_songs.end(), [&](const Song &s) { return allows(s, context); });
        if (start_with == "both" || start_with == "races") g_mp3[1] = g_mp3[1] || context == 1;
    }
    if (context == 0 && (start_with == "both" || start_with == "menus")) g_mp3[0] = true;
    // the pad in a race: D-pad down the next song, held the other music
    static std::chrono::steady_clock::time_point down_at;
    static bool down = false, switched = false;
    const bool held = context == 1 && !paused() && !native::tuning_panel::is_open() && (ps2::host_buttons() & kDown);
    const auto now = std::chrono::steady_clock::now();
    if (held && !down) down = true, switched = false, down_at = now;
    if (held && !switched && std::chrono::duration<double>(now - down_at).count() >= kHold) {
        switched = true;
        if (!g_mp3[1] && g_songs.empty()) std::fprintf(stderr, "[mp3] no songs in the MP3 folder: the game's music stays\n");
        else g_mp3[1] = !g_mp3[1], std::fprintf(stderr, "[mp3] race music: %s\n", g_mp3[1] ? "the player's songs" : "the game's");
    }
    if (!held && down) {
        down = false;
        if (!switched) {  // (a short press)
            if (g_active) next(context);
            else call(c, game::cJukeboxPlayer_Advance, {kJukebox}), std::fprintf(stderr, "[mp3] the game's next song\n");
        }
    }
    // which music. As the game does with its own (the lead 2026-12-22: "see how music is handled ingame"): into or out of a race,
    // out of the EA TRAX page, and switched to ours, a song starts from its beginning (the next one); switched back to the game's,
    // the game's next tune from its beginning (cJukeboxPlayer::Start(continuous): its own tune kept streaming under ours, so it
    // would come back half way); the pause menu pauses it with the game's (its voices stop).
    const std::vector<int> cand = candidates(context);
    // (the game stops its music at a race's start, a restart, going back to the menus, leaving EA TRAX's list - StopPlaying: m_StatePlay 0 -
    // and starts its next tune when it plays again; one of its tunes ending (4) and the next following is not that)
    const std::uint32_t state = ps2::ld32(kJukebox + kState);
    static std::uint32_t last_state = 0;
    if ((state == 0 && last_state != 0) || new_context || left_page) g_restart = true;
    last_state = state;
    const bool fresh = g_restart && state == 2;
    if (fresh) g_restart = false;
    const bool active = page ? g_preview >= 0 : g_mp3[context] && !cand.empty();
    if (page && active) {
        if (g_current != g_preview || !g_active) start(g_preview);
    } else if (active && ((!g_active && !g_restart) || fresh || std::find(cand.begin(), cand.end(), g_current) == cand.end())) {  // (a restart waiting: the song when the game's music starts)
        next(context);
    } else if (!active && g_active && !page && !new_context && !left_page && ps2::ld32(kJukebox + kPlaying)) {
        call(c, game::cJukeboxPlayer_Start, {kJukebox, 1u});
        std::fprintf(stderr, "[mp3] the game's music again: its next song from the start\n");
    }
    g_active = active;
    nfs_mp3_active(active);
    {  // the pause menu: the game's music paused, ours held with it
        const std::uint32_t sample = ps2::ld32(kJukebox + kPlaying);
        nfs_mp3_hold(sample && sample < 0x08000000u && ps2::ld32(sample + kSamplePaused) != 0);
    }
    splash_label(c);
    {
        const std::uint32_t v = jukebox_voice();
        static std::uint32_t told = 0xFFFFFFFEu;
        if (v != told && std::getenv("NFS_MP3_DEBUG")) std::fprintf(stderr, "[mp3] the jukebox's voice: %d (active %d, sample %08X)\n", static_cast<int>(v), active, ps2::ld32(kJukebox + kPlaying));
        told = v;
        nfs_mp3_voice(v);
    }
    if (active) {
        std::uint64_t st[4];
        nfs_mp3_status(st);
        if (st[3] && st[0] == g_gen.load() && g_ready.load() == g_gen.load()) {
            if (page) start(g_preview);  // (a preview plays again, as the page's own does after 30 s)
            else next(context);
        }
    }
#else
    (void)c;
#endif
}

void page_tick() { g_page_frame = ps2::frame_count(); }

void preview(ps2::Cpu &c, int song) {
    g_preview = song >= 0 && song < static_cast<int>(g_songs.size()) ? song : -1;
    if (g_preview >= 0 && !call(c, game::cJukeboxPlayer_IsPlaying, {kJukebox})) call(c, game::cJukeboxPlayer_Start, {kJukebox, 1u});  // (ours plays in its voices)
    if (g_preview < 0) call(c, game::cJukeboxPlayer_Stop, {kJukebox});  // (as the game's list does when left upwards)
}

namespace {
// sound::jukebox::GetCurrentTrack(void): a song of ours, its own number (the song splash shows it when it changes)
bool get_current_track(ps2::Cpu &c) {
    if (!g_active) return false;
    c.r[2].sd[0] = static_cast<std::int32_t>(kTrackBase + (g_gen.load() & 0xFFFF));
    return true;
}
// GetTrackName / Artist / Label(int category, int tune): for the current track (-1) or ours, our song's
bool track_text(ps2::Cpu &c, std::uint32_t at) {
    const std::int32_t tune = static_cast<std::int32_t>(c.r[5].w[0]);
    if (!g_active || (tune != -1 && tune < static_cast<std::int32_t>(kTrackBase))) return false;
    c.r[2].sd[0] = static_cast<std::int32_t>(at);
    return true;
}
bool get_track_name(ps2::Cpu &c) { return track_text(c, kTexts); }
bool get_track_artist(ps2::Cpu &c) { return track_text(c, kTexts + 0x100u); }
bool get_track_label(ps2::Cpu &c) { return track_text(c, kTexts + 0x200u); }
}  // namespace

}  // namespace native::mp3_player

NFS_NATIVE(game::sound_jukebox_GetCurrentTrack_hook, "sound::jukebox::GetCurrentTrack", native::mp3_player::get_current_track);
NFS_NATIVE(game::sound_jukebox_GetTrackName_hook, "sound::jukebox::GetTrackName", native::mp3_player::get_track_name);
NFS_NATIVE(game::sound_jukebox_GetTrackArtist_hook, "sound::jukebox::GetTrackArtist", native::mp3_player::get_track_artist);
NFS_NATIVE(game::sound_jukebox_GetTrackLabel_hook, "sound::jukebox::GetTrackLabel", native::mp3_player::get_track_label);
