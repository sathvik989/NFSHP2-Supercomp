// The cops' places laid by hand (H113), used in place of the track file's as the track loads.
//
// A track's cop data is one chunk 0x80034500 (PURSUIT_SYSTEM.md section 1): sub-chunks 0x34510 speed traps (u32 count,
// RadarTrapInfo 0x20: Name[16], Centre +0x10, BeACopSpawnSpot +0x18, BeACopReverseSpawnSpot +0x1C), 0x34520 roadblocks
// (u32 count, RoadblockInfo 0x1C: Name[16], Centre +0x10, bits +0x18: Direction:2 SpikeSide:2 Difficulty:2
// RoadClosureSpot:1), 0x34530 landmarks (u32 count, Landmark 0x3C: NumVerts, VertsForArea[6] +4, LandmarkType +0x34,
// IsUncloakTrigger +0x38). LoaderCops(bChunk *) (beta 0x002225F8, release 0x00227DC0, the same code) only points
// tCopManager::SpeedTrapData / RoadblockData and LandmarkData at them; UnloaderCops zeroes them again. The cop manager
// reads them at each race's start (InitSpeedTrapStructures / InitRoadBlockStructures: each snapped to its nearest racing
// route point; at most 64 of each in the chunk: RealRoadBlockIndexFromDataIndex[64] is written for every entry).
// With a cops<N>.txt for the loading track (Modern mode): a chunk built from it in a small block of the game's heap
// (taken once with bMalloc), the game's LoaderCops given that in place of the file's.

#include "exact_parse.hpp"
#include "paths.hpp"
#include "new_tracks.hpp"
#include "cops_edit.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace native::cops_edit {

namespace {

constexpr std::size_t kMax = 64;
constexpr std::uint32_t kBlockSize = 0x4000u;

std::string dir() {
    const char *d = std::getenv("NFS_TRACK_DIR");
    return d && *d ? d : native::paths::data("track_editor");
}

int current_track() { return static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters)); }

float ldf(std::uint32_t a) { return std::bit_cast<float>(ps2::ld32(a)); }
void stf(std::uint32_t a, float v) { ps2::st32(a, std::bit_cast<std::uint32_t>(v)); }

std::string name_at(std::uint32_t a) {
    std::string s;
    for (std::uint32_t k = 0; k < 16; ++k) {
        const char ch = static_cast<char>(ps2::ld8(a + k));
        if (!ch) break;
        s += ch == ' ' ? '_' : ch;
    }
    return s;
}
void put_name(std::uint32_t a, const std::string &name) {
    for (std::uint32_t k = 0; k < 16; ++k) ps2::st8(a + k, k < 15 && k < name.size() ? static_cast<std::uint8_t>(name[k]) : 0);
}

std::uint32_t g_block = 0;  // (0: not yet; 1: none to be had)

std::uint32_t block(ps2::Cpu &c) {
    if (!g_block) {
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            c.r[29].sd[0] = static_cast<std::int32_t>((c.r[29].w[0] - 0x400u) & ~15u);
            c.r[4].sd[0] = static_cast<std::int32_t>(kBlockSize), c.r[5].sd[0] = static_cast<std::int32_t>(game::DebugString), c.r[6].sd[0] = 0, c.r[7].sd[0] = 0x10;
            ps2::call(c, game::bMalloc, 32);
            g_block = c.r[2].w[0];
        }
        c = saved;
        if (!g_block) g_block = 1;
    }
    return g_block > 1 ? (g_block + 15u) & ~15u : 0u;
}

// LoaderCops(bChunk *): a track with a cops<N>.txt gets a chunk built from it (Modern)
bool loader(ps2::Cpu &c) {
    const std::uint32_t chunk = c.r[4].w[0];
    if (!chunk || ps2::ld32(chunk) != 0x80034500u || !native::modern_mode::on() || !native::modern_memory::limits_on()) return false;
    const int track = current_track();
    if (!exists(track)) return false;
    Set set = read(track);
    const std::uint32_t at = block(c);
    if (!at) return false;
    const std::size_t nt = std::min(set.traps.size(), kMax), nb = std::min(set.blocks.size(), kMax), nl = std::min<std::size_t>(set.landmarks.size(), 200);
    const std::uint32_t st = 8u + 4u + 0x20u * static_cast<std::uint32_t>(nt), sb = 8u + 4u + 0x1Cu * static_cast<std::uint32_t>(nb),
                        sl = 8u + 4u + 0x3Cu * static_cast<std::uint32_t>(nl);
    if (8u + st + sb + sl > kBlockSize) return false;
    ps2::st32(at, 0x80034500u);
    ps2::st32(at + 4u, st + sb + sl);
    std::uint32_t p = at + 8u;
    ps2::st32(p, 0x34510u), ps2::st32(p + 4u, st - 8u), ps2::st32(p + 8u, static_cast<std::uint32_t>(nt));
    for (std::size_t k = 0; k < nt; ++k) {
        const Trap &t = set.traps[k];
        const std::uint32_t r = p + 12u + 0x20u * static_cast<std::uint32_t>(k);
        put_name(r, t.name);
        stf(r + 0x10u, t.x), stf(r + 0x14u, t.y);
        ps2::st32(r + 0x18u, t.forward_start ? 1u : 0u), ps2::st32(r + 0x1Cu, t.reverse_start ? 1u : 0u);
    }
    p += st;
    ps2::st32(p, 0x34520u), ps2::st32(p + 4u, sb - 8u), ps2::st32(p + 8u, static_cast<std::uint32_t>(nb));
    for (std::size_t k = 0; k < nb; ++k) {
        const Block &b = set.blocks[k];
        const std::uint32_t r = p + 12u + 0x1Cu * static_cast<std::uint32_t>(k);
        put_name(r, b.name);
        stf(r + 0x10u, b.x), stf(r + 0x14u, b.y);
        ps2::st32(r + 0x18u, static_cast<std::uint32_t>(b.direction & 3) | static_cast<std::uint32_t>(b.spike_side & 3) << 2 |
                                 static_cast<std::uint32_t>(b.difficulty & 3) << 4 | (b.closure ? 1u : 0u) << 6);
    }
    p += sb;
    ps2::st32(p, 0x34530u), ps2::st32(p + 4u, sl - 8u), ps2::st32(p + 8u, static_cast<std::uint32_t>(nl));
    for (std::size_t k = 0; k < nl; ++k) {
        const Landmark &m = set.landmarks[k];
        const std::uint32_t r = p + 12u + 0x3Cu * static_cast<std::uint32_t>(k);
        const std::size_t nv = std::min<std::size_t>(m.verts.size(), 6);
        ps2::st32(r, static_cast<std::uint32_t>(nv));
        for (std::size_t v = 0; v < 6; ++v)
            stf(r + 4u + 8u * static_cast<std::uint32_t>(v), v < nv ? m.verts[v][0] : 0.0f), stf(r + 8u + 8u * static_cast<std::uint32_t>(v), v < nv ? m.verts[v][1] : 0.0f);
        ps2::st32(r + 0x34u, static_cast<std::uint32_t>(m.type)), ps2::st32(r + 0x38u, m.uncloak ? 1u : 0u);
    }
    std::fprintf(stderr, "[cops] track %d: %zu speed traps, %zu roadblocks, %zu landmarks from %s (in place of the track file's)%s\n", track, nt, nb, nl,
                 file_of(track).c_str(), set.traps.size() > kMax || set.blocks.size() > kMax ? " - over 64 cut (the game's tables)" : "");
    c.r[4].sd[0] = static_cast<std::int32_t>(at);
    return false;
}

}  // namespace

std::string file_of(int track) { return dir() + "/cops" + std::to_string(native::new_tracks::layout_of(track)) + ".txt"; }  // (a time-of-day copy: its layout's)

bool exists(int track) { return std::filesystem::exists(file_of(track)); }

Set read(int track) {
    Set set;
    std::ifstream in(file_of(track));
    std::string line;
    while (std::getline(in, line)) {
        native::exact::Words w(line);
        std::string word;
        if (!(w >> word) || word[0] == '#') continue;
        if (word == "trap") {
            Trap t;
            int f = 0, r = 0;
            if (w >> t.name >> t.x >> t.y >> f >> r) t.forward_start = f != 0, t.reverse_start = r != 0, set.traps.push_back(t);
        } else if (word == "block") {
            Block b;
            int closure = 0;
            if (w >> b.name >> b.x >> b.y >> b.direction >> b.spike_side >> b.difficulty >> closure) b.closure = closure != 0, set.blocks.push_back(b);
        } else if (word == "landmark") {
            Landmark m;
            int uncloak = 0, n = 0;
            if (w >> m.type >> uncloak >> n) {
                m.uncloak = uncloak != 0;
                for (int k = 0; k < n && k < 6; ++k) {
                    std::array<float, 2> v{};
                    if (!(w >> v[0] >> v[1])) break;
                    m.verts.push_back(v);
                }
                if (m.verts.size() >= 3) set.landmarks.push_back(m);
            }
        }
    }
    return set;
}

void write(int track, const Set &set) {
    std::filesystem::create_directories(dir());
    if (set.empty() && !exists(track)) return;
    std::ofstream out(file_of(track));
    out << "# the track editor's cops (track_editor.cpp COPS, cops_edit.cpp: used in place of the track file's at its load):\n"
           "# trap NAME x y beacop_forward beacop_reverse | block NAME x y direction(0 both 1 fwd 2 rev) spike_side difficulty closure\n"
           "# | landmark type uncloak n x0 y0 .. (a polygon of 3..6 points; the type is the place the cops' speech names)\n";
    for (const Trap &t : set.traps) out << "trap " << t.name << ' ' << t.x << ' ' << t.y << ' ' << t.forward_start << ' ' << t.reverse_start << '\n';
    for (const Block &b : set.blocks)
        out << "block " << b.name << ' ' << b.x << ' ' << b.y << ' ' << b.direction << ' ' << b.spike_side << ' ' << b.difficulty << ' ' << b.closure << '\n';
    for (const Landmark &m : set.landmarks) {
        out << "landmark " << m.type << ' ' << m.uncloak << ' ' << m.verts.size();
        for (const auto &v : m.verts) out << ' ' << v[0] << ' ' << v[1];
        out << '\n';
    }
}

Set loaded() {
    Set set;
    if (const std::uint32_t t = ps2::ld32(game::tCopManager_SpeedTrapData)) {
        const std::uint32_t n = std::min<std::uint32_t>(ps2::ld32(t), 200);
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::uint32_t r = t + 4u + 0x20u * k;
            set.traps.push_back({name_at(r), ldf(r + 0x10u), ldf(r + 0x14u), ps2::ld32(r + 0x18u) != 0, ps2::ld32(r + 0x1Cu) != 0});
        }
    }
    if (const std::uint32_t b = ps2::ld32(game::tCopManager_RoadblockData)) {
        const std::uint32_t n = std::min<std::uint32_t>(ps2::ld32(b), 200);
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::uint32_t r = b + 4u + 0x1Cu * k, bits = ps2::ld32(r + 0x18u);
            set.blocks.push_back({name_at(r), ldf(r + 0x10u), ldf(r + 0x14u), static_cast<int>(bits & 3), static_cast<int>((bits >> 2) & 3),
                                  static_cast<int>((bits >> 4) & 3), ((bits >> 6) & 1) != 0});
        }
    }
    if (const std::uint32_t l = ps2::ld32(game::LandmarkData)) {
        const std::uint32_t n = std::min<std::uint32_t>(ps2::ld32(l), 200);
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::uint32_t r = l + 4u + 0x3Cu * k;
            Landmark m;
            const std::uint32_t nv = std::min<std::uint32_t>(ps2::ld32(r), 6);
            for (std::uint32_t v = 0; v < nv; ++v) m.verts.push_back({ldf(r + 4u + 8u * v), ldf(r + 8u + 8u * v)});
            m.type = static_cast<std::int32_t>(ps2::ld32(r + 0x34u)), m.uncloak = ps2::ld32(r + 0x38u) != 0;
            set.landmarks.push_back(m);
        }
    }
    return set;
}

float route_z(float x, float y, float z) {
    float best = 60.0f;
    for (std::uint32_t n = 0; n < 100; ++n) {
        const std::uint32_t r = ps2::ld32(game::TheTrackRouteManager + 0x10u + 4u * n);
        if (!r) continue;
        const std::uint32_t np = std::min<std::uint32_t>(ps2::ld32(r + 0x10u), 1024u);
        for (std::uint32_t i = 0; i < np; ++i) {
            const std::uint32_t p = r + 0x428u + 0x70u * i;
            const float dx = ldf(p) - x, dy = ldf(p + 4u) - y, d = dx * dx + dy * dy;
            if (d < best * best) best = std::sqrt(d), z = ldf(p + 8u);
        }
    }
    return z;
}


// NFS_COPS_DUMP=1 (H114: which of the track's traps / roadblocks the cop manager kept at the race's start): 600 frames
// into a race, the tCopManager (pCopManager) scanned for pointers into the loaded chunk's names - each kept tSpeedTrap
// holds its Name (+0x10: position +4, DistanceAroundTrack +0x14), each tRoadBlock its Name (+0x20: RoutePoint +0x24,
// position +0x44, DistanceAroundTrack +0x64) - so it reads the same in both builds. Read only.
void dump_kept() {
    static const bool on = [] { const char *e = std::getenv("NFS_COPS_DUMP"); return e && *e == '1'; }();
    static int frames = 0;
    if (!on || !ps2::ld32(game::InGameFlag)) {
        frames = 0;
        return;
    }
    if (++frames != 600) return;
    const std::uint32_t mgr = ps2::ld32(game::pCopManager), traps = ps2::ld32(game::tCopManager_SpeedTrapData), blocks = ps2::ld32(game::tCopManager_RoadblockData);
    if (!mgr || !traps || !blocks) return;
    const std::uint32_t tn = ps2::ld32(traps), bn = ps2::ld32(blocks);
    const std::uint32_t t0 = traps + 4u, t1 = t0 + 0x20u * tn, b0 = blocks + 4u, b1 = b0 + 0x1Cu * bn;
    int kept_t = 0, kept_b = 0;
    for (std::uint32_t a = mgr; a < mgr + 0x3000u; a += 4) {
        const std::uint32_t v = ps2::ld32(a);
        if (v >= t0 && v < t1 && (v - t0) % 0x20u == 0) {
            const std::uint32_t e = a - 0x10u;
            std::fprintf(stderr, "[copsdump] trap %-16s data %2u at (%.0f %.0f) dat %.0f flags %u\n", name_at(v).c_str(), (v - t0) / 0x20u, ldf(e + 4u), ldf(e + 8u),
                         ldf(e + 0x14u), ps2::ld32(e + 0x18u));
            ++kept_t;
        } else if (v >= b0 && v < b1 && (v - b0) % 0x1Cu == 0) {
            const std::uint32_t e = a - 0x20u, pt = ps2::ld32(e + 0x24u);
            std::fprintf(stderr, "[copsdump] block %-16s data %2u at (%.0f %.0f) dat %.0f width %.1f route r%d.%u\n", name_at(v).c_str(), (v - b0) / 0x1Cu,
                         ldf(e + 0x44u), ldf(e + 0x48u), ldf(e + 0x64u), ldf(e + 0x2Cu), pt ? ps2::ld8(pt + 0x6Fu) : -1,
                         pt && ps2::ld32(e + 0x28u) ? (pt - ps2::ld32(e + 0x28u) - 0x428u) / 0x70u : 0u);
            ++kept_b;
        }
    }
    std::fprintf(stderr, "[copsdump] kept %d of %u speed traps, %d of %u roadblocks (pCopManager 0x%08X)\n", kept_t, tn, kept_b, bn, mgr);
}

}  // namespace native::cops_edit

NFS_NATIVE(game::LoaderCops_hook, "LoaderCops", native::cops_edit::loader);
