// The night mode's grade (night.hpp).

#include "night.hpp"

#include "new_tracks.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"
#include "ps2/memory.hpp"

#include <bit>
#include <cmath>
#include <cstring>
#include <vector>

#include <cstdio>
#include <cstdlib>

namespace native::night {

namespace {

std::array<float, 3> parse(const char *name, std::array<float, 3> v) {
    if (const char *e = std::getenv(name)) std::sscanf(e, "%f,%f,%f", &v[0], &v[1], &v[2]);
    return v;
}

}  // namespace

// The flares' look by type (LightFlareParameterIndicies: two eLightFlareParams a type, 0x3C bytes: MinColour / MaxColour
// float[4] at +8 / +24, 0..128): on a night track type 9 (the tunnel lamps', our street lamps') gets a sodium-tinted copy
// (in the reserve after the flares); restored as soon as it is not
namespace {
constexpr std::uint32_t kParamTable = 0x002D62D8u;  // LightFlareParameterIndicies (release)
constexpr std::uint32_t kTinted = native::modern_memory::kNightFlares + native::modern_memory::kNightFlaresCount * 0x50u;
std::uint32_t g_saved[2] = {0, 0};
void tint_flares(bool night) {
    const std::uint32_t slot = kParamTable + 9u * 8u;
    if (night && !g_saved[0] && native::modern_memory::limits_on()) {
        const float tint[3] = {1.0f, 0.68f, 0.34f};
        for (std::uint32_t k = 0; k < 2; ++k) {
            const std::uint32_t from = ps2::ld32(slot + k * 4u), to = kTinted + k * 0x40u;
            if (!from) continue;
            for (std::uint32_t b = 0; b < 0x3C; b += 4) ps2::st32(to + b, ps2::ld32(from + b));
            for (std::uint32_t c = 0; c < 3; ++c)
                for (const std::uint32_t at : {to + 8u + c * 4u, to + 24u + c * 4u})
                    ps2::st32(at, std::bit_cast<std::uint32_t>(std::bit_cast<float>(ps2::ld32(at)) * tint[c]));
            g_saved[k] = from;
            ps2::st32(slot + k * 4u, to);
        }
    } else if (!night && g_saved[0]) {
        for (std::uint32_t k = 0; k < 2; ++k)
            if (g_saved[k]) ps2::st32(slot + k * 4u, g_saved[k]), g_saved[k] = 0;
    }
}
}  // namespace

void game_tick() {
    tint_flares(native::new_tracks::racing_night_track());
    if (!native::new_tracks::racing_night_track()) return;
    const std::uint32_t info = ps2::ld32(game::CurrentTrackInfo);
    if (info && ps2::ld16(info + 0x44u) != 3u) ps2::st16(info + 0x44u, 3);  // TimeOfDay
}

// The street lamps' glows (the lead 2026-11-22: "the street lamps lit"): the game's own world light flares, its tunnel lamps'
// kind (type 9: eRenderWorldLightFlares draws every flare in LightFlarePackList's packs, as on the PS2), one a lamp head, in
// the Modern reserve (kNightFlares) and linked at the end of the first pack's list (pack + 0x38). The unloader only unlinks
// the pack (UnloaderLightList: its flares never freed), and a loaded pack's list is built anew (LoaderLightList): ours are
// linked again whenever the list's end is not our last one (a new pack, or the same address loaded again)
namespace {
constexpr std::uint32_t kPackList = 0x0032FA20u;  // LightFlarePackList (release)
struct Head {
    float x, y, z;
};
std::vector<Head> g_heads;
std::uint32_t g_pack = 0;
std::size_t g_linked = 0;
std::uint32_t flare(std::size_t k) { return native::modern_memory::kNightFlares + static_cast<std::uint32_t>(k) * 0x50u; }
void write_flare(std::size_t k, const Head &h) {
    const std::uint32_t f = flare(k);
    for (std::uint32_t b = 0; b < 0x50; b += 4) ps2::st32(f + b, 0);
    ps2::st32(f + 0x08, 0x5354524Cu + static_cast<std::uint32_t>(k));  // NameHash (ours: "STRL" + k)
    ps2::st8(f + 0x0C, 1);  // Enabled
    ps2::st8(f + 0x0D, 9);  // Type: the tunnel lamps' flare
    const char name[] = "EF_STREETLAMP";
    for (std::uint32_t b = 0; b < sizeof name; ++b) ps2::st8(f + 0x10 + b, static_cast<std::uint8_t>(name[b]));
    ps2::st32(f + 0x30, std::bit_cast<std::uint32_t>(h.x)), ps2::st32(f + 0x34, std::bit_cast<std::uint32_t>(h.y));
    ps2::st32(f + 0x38, std::bit_cast<std::uint32_t>(h.z));
    ps2::st32(f + 0x40, 0), ps2::st32(f + 0x44, 0), ps2::st32(f + 0x48, std::bit_cast<std::uint32_t>(-1.0f));  // facing down
}
void link(std::uint32_t list, std::size_t k) {  // at the list's end
    const std::uint32_t f = flare(k), last = ps2::ld32(list + 4);
    ps2::st32(f + 0, list), ps2::st32(f + 4, last);
    ps2::st32(last + 0, f), ps2::st32(list + 4, f);
}
}  // namespace

void street_head(float x, float y, float z) {
    if (!on() || !native::modern_memory::limits_on() || !std::isfinite(x + y + z)) return;
    const std::uint32_t pack = ps2::ld32(kPackList);
    if (!pack || pack == kPackList) return;
    const std::uint32_t list = pack + 0x38u;
    // the list as we left it? (else: a pack loaded since - ours linked again)
    if (pack != g_pack || (g_linked && ps2::ld32(list + 4) != flare(g_linked - 1))) {
        if (pack != g_pack) g_heads.clear();
        g_pack = pack, g_linked = 0;
        for (std::size_t k = 0; k < g_heads.size(); ++k) link(list, k), g_linked = k + 1;
    }
    for (const Head &h : g_heads)
        if (std::fabs(h.x - x) + std::fabs(h.y - y) + std::fabs(h.z - z) < 0.5f) return;
    if (g_heads.size() >= native::modern_memory::kNightFlaresCount) return;
    g_heads.push_back({x, y, z});
    write_flare(g_heads.size() - 1, g_heads.back());
    link(list, g_heads.size() - 1);
    g_linked = g_heads.size();
}

bool on() {
    static const bool forced = [] { const char *e = std::getenv("NFS_NIGHT"); return e && *e == '1'; }();
    return forced || native::new_tracks::racing_night_track();
}

// (first values, to be set by eye: the sunset's warm colours to a dark blue night - the prelit world at ~1/5, bluer; the
// sun a faint cool moon; the ambient a deep blue)
const std::array<float, 3> &world() {
    static const std::array<float, 3> v = parse("NFS_NIGHT_WORLD", {0.17f, 0.20f, 0.30f});
    return v;
}
const std::array<float, 3> &light() {
    static const std::array<float, 3> v = parse("NFS_NIGHT_LIGHT", {0.14f, 0.17f, 0.26f});
    return v;
}
const std::array<float, 3> &ambient() {
    static const std::array<float, 3> v = parse("NFS_NIGHT_AMBIENT", {0.22f, 0.26f, 0.38f});
    return v;
}

}  // namespace native::night
