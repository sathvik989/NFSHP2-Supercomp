// The game's compressed files (.LZC, COMP) from bytes unpacked ahead of time (H145 stage 2b+, the Kraken route; the lead
// 2026-12-14: "we need to prepare for the kraken chip, so for that we need uncompressed assets").
//
// LZDecompress(uint8* src, uint8* dst) (beta 0x001B1658) has one caller, ResourceFile::LoadResourceIfFileTransferFinished:
// the packed file is read whole into a buffer of its own size (pool | 8), the unpacked size taken from its header
// (+0x8), a buffer of that size allocated (pool 0x40), LZDecompress fills it, the packed buffer is freed. This hook does
// the last step from scripts/unpack_assets.py's files instead of decoding: every allocation, read and call around it
// stays the game's, so memory ends the same (only the decoding's emulated time is gone - a load may finish a vsync
// earlier; never inside a race).
// - The file: <dir>/lzc/<key>.bin, key = fnv64 of the packed stream (unpack_assets.py), or the key in the marker a
//   hollowed disc image carries after the 16-byte header ("NFSU" + key: the package's disc with the packed bodies
//   cleared, so they cost nothing in a Kraken-compressed package).
// - No file for a stream (a stitched track's own .LZC, a file not unpacked): the game's own LZDecompress runs.
// - MODERN MODE ONLY. In Original the game's own decoder runs: with the copy the race is the same (the gameplay oracle,
//   1452 frames, every copy byte-checked) but the whole-memory oracle parts at its first checkpoint (frame 15) - the
//   decoding's emulated time is gone, so the boot's loads end at another point. NFS_UNPACKED_ORIGINAL=1: in Original too
//   (tests; a hollowed image needs it in both modes).
// - NFS_UNPACKED=<dir>: on (unset: games/nfshp2release/unpacked when it is there, since 2026-12-15; =0: off). NFS_UNPACKED_CHECK=1: each copy is also decoded here from the packed bytes and compared
//   (not for a hollowed image). Off by default for now.

#include "game/game.hpp"
#include "modern_mode.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace native::unpacked_assets {
namespace {

constexpr std::uint32_t kComp = 0x504D4F43u;  // "COMP"
constexpr std::uint32_t kMarker = 0x5553464Eu;  // "NFSU"

// (the lead, 2026-12-15: "make unpacked the default on PC too" - the console always reads the unpacked files, and a
// recording from the boot replays only where loads take the same game time) unset: the run folder's
// games/nfshp2release/unpacked when it is there (scripts/unpack_assets.py makes it); NFS_UNPACKED=0: the game's decoder
const std::string &dir() {
    static const std::string d = [] {
        const char *e = std::getenv("NFS_UNPACKED");
        if (e && *e == '0' && !e[1]) return std::string();
        if (e && *e) return std::string(e);
        const std::string fallback = "games/nfshp2release/unpacked";
        std::FILE *index = std::fopen((fallback + "/lzc/index.txt").c_str(), "r");
        if (!index) return std::string();
        std::fclose(index);
        return fallback;
    }();
    return d;
}

std::uint64_t fnv64(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

// LZDecompress, for NFS_UNPACKED_CHECK
std::vector<std::uint8_t> decode(const std::uint8_t *src) {
    std::uint32_t packed;
    std::memcpy(&packed, src + 12, 4);
    std::vector<std::uint8_t> out;
    if (src[6] == 1 && src[7] == 0) return std::vector<std::uint8_t>(src + 16, src + packed);
    const std::uint8_t *s = src + 16, *const end = src + packed;
    std::uint32_t flags = 1;
    while (s != end) {
        if (flags == 1) flags = s[0] | 0x10000u | static_cast<std::uint32_t>(s[1]) << 8, s += 2;
        for (int k = s > end - 0x20 ? 0 : 15; k != -1; --k, flags >>= 1) {
            if (!(flags & 1)) {
                out.push_back(*s++);
                continue;
            }
            const std::uint8_t b0 = s[0], b1 = s[1];
            s += 2;
            std::size_t at = out.size() - ((b0 & 0xF0u) << 4 | b1);
            for (std::uint32_t j = 0; j < (b0 & 0x0Fu) + 3u; ++j) out.push_back(out[at + j]);
        }
    }
    return out;
}

struct Entry { std::uint32_t unpacked; std::string name; };
std::unordered_map<std::uint64_t, Entry> g_index;

void load_index() {
    std::ifstream f(dir() + "/lzc/index.txt");
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        char key[17] = {}, name[256] = {};
        unsigned unpacked = 0, packed = 0;
        if (std::sscanf(line.c_str(), "%16s %u %u %255[^\n]", key, &unpacked, &packed, name) >= 3)
            g_index[std::strtoull(key, nullptr, 16)] = {unpacked, name};
    }
    std::fprintf(stderr, "[unpacked] %zu unpacked files in %s/lzc\n", g_index.size(), dir().c_str());
}

// LZDecompress(uint8* p_src_first, uint8* p_dst_first) -> the bytes written
bool lz_decompress(ps2::Cpu &c) {
    // NFS_UNPACKED_TIME=1: the game's own decoder, timed (the comparison for the copy's times; nothing else changes)
    static bool reentry = false;
    static const bool time_game = [] { const char *e = std::getenv("NFS_UNPACKED_TIME"); return e && *e == '1'; }();
    if (reentry) return false;
    if (time_game) {
        const std::uint32_t src_at = c.r[4].w[0];
        const std::uint32_t packed = src_at ? ps2::ld32(src_at + 12u) : 0, unpacked = src_at ? ps2::ld32(src_at + 8u) : 0;
        const ps2::Reg128 ra = c.r[31];
        const auto t0 = std::chrono::steady_clock::now();
        {
            ps2::NoUnwind hold;
            reentry = true;
            ps2::call(c, game::LZDecompress, 32);
            reentry = false;
        }
        c.r[31] = ra;
        std::fprintf(stderr, "[unpacked] the game's decoder: %u -> %u bytes in %.1f ms\n", packed, unpacked,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return true;
    }
    static const bool original_too = [] { const char *e = std::getenv("NFS_UNPACKED_ORIGINAL"); return e && *e == '1'; }();
    if (dir().empty() || !(original_too || native::modern_mode::on())) return false;
    static std::once_flag once;
    std::call_once(once, load_index);
    const std::uint32_t src_at = c.r[4].w[0], dst_at = c.r[5].w[0];
    const std::uint8_t *src = src_at ? ps2::fast<std::uint8_t>(src_at) : nullptr;
    if (!src || !dst_at || ps2::load<std::uint32_t>(src) != kComp) return false;  // (the game's: returns 0)
    const std::uint32_t unpacked = ps2::load<std::uint32_t>(src + 8), packed = ps2::load<std::uint32_t>(src + 12);
    std::uint8_t *dst = ps2::fast<std::uint8_t>(dst_at);
    if (!dst || ps2::fast<std::uint8_t>(dst_at + unpacked - 1) != dst + unpacked - 1 || !ps2::fast<std::uint8_t>(src_at + packed - 1)) return false;
    const auto t0 = std::chrono::steady_clock::now();
    const bool hollow = packed >= 28 && ps2::load<std::uint32_t>(src + 16) == kMarker;
    const std::uint64_t key = hollow ? ps2::load<std::uint64_t>(src + 20) : fnv64(src, packed);
    const auto it = g_index.find(key);
    if (it == g_index.end() || it->second.unpacked != unpacked) {
        if (hollow) std::fprintf(stderr, "[unpacked] a hollowed file's key %016llx is not in %s/lzc: the load fails\n", static_cast<unsigned long long>(key), dir().c_str());
        return false;
    }
    char path[32];
    std::snprintf(path, sizeof path, "/lzc/%016llx.bin", static_cast<unsigned long long>(key));
    std::ifstream f(dir() + path, std::ios::binary);
    if (!f.read(reinterpret_cast<char *>(dst), unpacked)) {
        std::fprintf(stderr, "[unpacked] %s%s: short read - the game's decoder instead\n", dir().c_str(), path);
        return false;
    }
    static const bool check = [] { const char *e = std::getenv("NFS_UNPACKED_CHECK"); return e && *e == '1'; }();
    if (check && !hollow) {
        const std::vector<std::uint8_t> want = decode(src);
        const bool same = want.size() == unpacked && std::memcmp(want.data(), dst, unpacked) == 0;
        std::fprintf(stderr, "[unpacked] check %s: %s\n", it->second.name.c_str(), same ? "same" : "DIFFERENT");
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr, "[unpacked] %s: %u -> %u bytes copied in %.1f ms%s\n", it->second.name.c_str(), packed, unpacked, ms, hollow ? " (hollowed)" : "");
    c.r[2].sd[0] = static_cast<std::int32_t>(unpacked);
    return true;
}

}  // namespace
}  // namespace native::unpacked_assets

NFS_NATIVE(game::LZDecompress_hook, "LZDecompress", native::unpacked_assets::lz_decompress);
