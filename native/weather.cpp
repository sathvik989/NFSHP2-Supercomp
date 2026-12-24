// H142: rain and snow (weather.hpp). The alpha's UpdateStorm / RenderStorm, natively.
//
// The alpha's routine (ALPHA.md section 5, from its code), per player view (eView ids 1..3), per frame:
//   - count = trunc(WeatherQuery.Rain x 512) particles of 0x40 bytes (position, previous position, life, a random
//     amplitude, the ground's height), a random seed of the view's own;
//   - the camera's move since the last frame, its length capped at settings +0x34 (rain 1.0, snow 0.1);
//   - each particle: life - 1; position += settings velocity (+0 / +4 / +8: rain and snow fall on z, -0.5 / -0.02 a
//     frame) - the capped camera move, and x / y += amplitude x cos(a random angle) x settings +0x10 / +0x14 (0.1 / 0.1);
//   - one whose life is over, that left the view (eGetClipFlags) or reached the ground starts again: life = settings
//     +0x28 + random(settings +0x2C) frames (rain 16 + 0..15, snow 16 + 0..47), at depth 1 + random x 31 in front of the
//     camera on a disc of radius random x 2 x depth x tan(half the field of view) at a random angle, amplitude =
//     random(settings +0x30: rain 1.0, snow 0.1);
//   - drawn: a Gouraud, alpha-blended GS LINE from the position (head colour +0x20) to the previous position (tail
//     colour +0x24), ALPHA (Cs - Cd) x As + Cd, at the front of the depth range.
// The alpha's UpdateStorm reads RainStorm only (SnowStorm is in its .data with no reader): snow here is the same routine
// on SnowStorm's block.
//
// Ours: stepped by the loop's real time in 1/60 s frames (the same fall at 30, 60 and 120 loops a second); a particle is
// a quad from its head to where it was one frame ago, widened to a size on screen (the alpha's line is 1 of 640 GS
// pixels wide), depth-tested against the scene.
//   NFS_WEATHER=snow|rain   NFS_WEATHER_AMOUNT=<0..8> (1: the alpha's 512 a view)   NFS_WEATHER_SIZE=<GS pixels> (a
//   particle's width, default 1.5)   NFS_WEATHER_FLAKE=<metres> (a snow flake across, 0.06)   NFS_WEATHER_FOG=<intensity>
//   (snow's fog: an intensity that overrides the track's; default 0, the track's own)   NFS_WEATHER_LOG=1 (once a second: particles, restarts a frame)

#include "new_tracks.hpp"
#include "weather.hpp"

#include "modern_mode.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

namespace native::weather {

namespace {

// the alpha's 0x50-byte settings blocks (its .data, 0x2624E0 / 0x262530)
struct Settings {
    float velocity[3];  // +0x00: units a frame (z up)
    float drift[2];     // +0x10, +0x14
    std::uint32_t head, tail;  // +0x20, +0x24: ABGR, alpha 0x80 = 1
    int life, life_random;     // +0x28, +0x2C: frames
    float amplitude;           // +0x30
    float camera_cap;          // +0x34
};
constexpr Settings kRain = {{0.0f, 0.0f, -0.5f}, {0.1f, 0.1f}, 0x40646060u, 0x14646060u, 16, 16, 1.0f, 1.0f};
constexpr Settings kSnow = {{0.0f, 0.0f, -0.02f}, {0.1f, 0.1f}, 0x80BEC4C4u, 0x14646060u, 16, 48, 0.1f, 0.1f};
constexpr int kAlphaCount = 512;  // the alpha's particles a view at WeatherQuery.Rain 1.0
constexpr float kNear = 1.0f, kDepth = 31.0f;  // a particle starts 1 + random x 31 in front of the camera

int kind() {  // 0 none, 1 rain, 2 snow
    static const int k = [] {
        const char *v = std::getenv("NFS_WEATHER");
        const int k = !v ? 0 : std::strcmp(v, "snow") == 0 ? 2 : std::strcmp(v, "rain") == 0 ? 1 : 0;
        if (k) std::fprintf(stderr, "[weather] NFS_WEATHER=%s: the alpha's %s, drawn natively (Modern mode only)\n", v, k == 2 ? "snow" : "rain");
        return k;
    }();
    // (the lead 2026-12-12: snow as a weather choice on the track select) a snow copy of a track raced: snow
    return k ? k : native::new_tracks::racing_snow_track() ? 2 : 0;
}

float env_float(const char *name, float fallback, float lo, float hi) {
    const char *v = std::getenv(name);
    return v && *v ? std::clamp(static_cast<float>(std::atof(v)), lo, hi) : fallback;
}

struct Particle {
    float position[3];
    float life;       // frames left
    float amplitude;
};

struct Storm {
    std::vector<Particle> particles;
    std::uint32_t seed = 0x2F6E2B1u;
    float camera[3] = {};
    float against[3] = {};  // a particle's move against the camera, units a frame
    bool started = false;
    std::uint64_t frame = ~0ull;
};

std::unordered_map<std::int32_t, Storm> g_storms;  // by eView id (the game thread only)

float random01(std::uint32_t &seed) {  // (the port's own generator: the game's seeds are not touched)
    seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
    return static_cast<float>(seed >> 8) * (1.0f / 16777216.0f);
}

// rows 0..2 the camera's axes in the world (row 2: forward), row 3 its position; false: no inverse
bool camera_pose(const std::array<float, 16> &wv, double pose[16]) {
    double m[16], inv[16];
    for (int i = 0; i < 16; ++i) m[i] = wv[i];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!(std::fabs(det) > 1e-12)) return false;
    for (int i = 0; i < 16; ++i) pose[i] = inv[i] / det;
    return true;
}

// Under cover (the lead, 2026-12-11: "fix the tyre and snow particles to stop when in a tunnel"): the game's own answer -
// the track's reverb areas (SoundScape::ReverbAreaArray, the track file's chunk 0x38010: tunnels, caves, mines,
// overpasses, the hangar, the barn; SoundScapeIsInsideTunnel is "the listener is in one"), each a set of triangles on the
// ground plane (SoundArea: NumAreaVerts +8, AreaVerts +0xC (x, y), NumAreaFaces +0x10, AreaFaces +0x14 (3 indexes); a
// point is in the area when in one of them - SoundArea::IsPointInArea). Read only, the track's loaded data; read again
// when the track's areas change. Areas that are open to the sky by their names are left out
// (NFS_WEATHER_OPEN_AREAS=<part of a name>,...; default RockWalls,WaterfallVerb,Jump). Flat: a road over a tunnel is "in".
struct Cover {
    float lo[2], hi[2];
    std::vector<std::array<float, 6>> triangles;
    bool mine = false;
};
std::vector<Cover> g_cover;
std::uint64_t g_cover_frame = ~0ull;
std::uint32_t g_cover_key[3] = {~0u, 0u, 0u};

void cover_frame() {
    const std::uint64_t frame = ps2::frame_count();
    if (g_cover_frame == frame) return;
    g_cover_frame = frame;
    const std::uint32_t n = std::min<std::uint32_t>(guest::rd<std::uint32_t>(game::SoundScape_NumReverbAreas), 32u);
    const std::uint32_t key[3] = {n, n ? guest::rd<std::uint32_t>(game::SoundScape_ReverbAreaArray + 0xCu) : 0u, guest::rd<std::uint32_t>(game::CurrentTrackInfo)};
    if (key[0] == g_cover_key[0] && key[1] == g_cover_key[1] && key[2] == g_cover_key[2]) return;
    std::copy(key, key + 3, g_cover_key);
    g_cover.clear();
    static const std::string open = [] { const char *e = std::getenv("NFS_WEATHER_OPEN_AREAS"); return std::string(e ? e : "RockWalls,WaterfallVerb,Jump"); }();
    static const bool log = std::getenv("NFS_WEATHER_LOG") != nullptr;
    for (std::uint32_t a = 0; a < n; ++a) {
        const std::uint32_t area = game::SoundScape_ReverbAreaArray + 0x7Cu * a;
        std::string name;
        for (std::uint32_t at = guest::rd<std::uint32_t>(area), k = 0; at && k < 32; ++k) {
            const char c = static_cast<char>(guest::rd<std::uint8_t>(at + k));
            if (!c) break;
            name += c;
        }
        bool sky = false;
        for (std::size_t from = 0; from < open.size();) {
            const std::size_t to = std::min(open.find(',', from), open.size());
            if (to > from && name.find(open.substr(from, to - from)) != std::string::npos) sky = true;
            from = to + 1;
        }
        const std::uint32_t verts = guest::rd<std::uint32_t>(area + 0x8u), vert = guest::rd<std::uint32_t>(area + 0xCu);
        const std::uint32_t faces = guest::rd<std::uint32_t>(area + 0x10u), face = guest::rd<std::uint32_t>(area + 0x14u);
        if (sky || !vert || !face || verts > 4096u || faces > 4096u) {
            if (log) std::fprintf(stderr, "[weather] reverb area %u \"%s\": left out%s\n", a, name.c_str(), sky ? " (open to the sky)" : "");
            continue;
        }
        Cover c{{1e30f, 1e30f}, {-1e30f, -1e30f}, {}, name.compare(0, 4, "Mine") == 0};
        for (std::uint32_t f = 0; f < faces; ++f) {
            std::array<float, 6> t{};
            bool good = true;
            for (std::uint32_t k = 0; k < 3 && good; ++k) {
                const std::uint32_t i = guest::rd<std::uint32_t>(face + 12u * f + 4u * k);
                if (i >= verts) { good = false; break; }
                for (std::uint32_t d = 0; d < 2; ++d) t[2 * k + d] = guest::rd<float>(vert + 8u * i + 4u * d);
            }
            if (!good) continue;
            for (std::uint32_t k = 0; k < 6; ++k) c.lo[k & 1] = std::min(c.lo[k & 1], t[k]), c.hi[k & 1] = std::max(c.hi[k & 1], t[k]);
            c.triangles.push_back(t);
        }
        if (log) std::fprintf(stderr, "[weather] reverb area %u \"%s\": under cover, %zu triangles, x %.0f..%.0f y %.0f..%.0f\n", a, name.c_str(), c.triangles.size(),
                              static_cast<double>(c.lo[0]), static_cast<double>(c.hi[0]), static_cast<double>(c.lo[1]), static_cast<double>(c.hi[1]));
        if (!c.triangles.empty()) g_cover.push_back(std::move(c));
    }
}

bool inside(const Cover &c, float x, float y) {
    if (x < c.lo[0] || x > c.hi[0] || y < c.lo[1] || y > c.hi[1]) return false;
    for (const std::array<float, 6> &t : c.triangles) {
        const float d0 = (t[2] - t[0]) * (y - t[1]) - (t[3] - t[1]) * (x - t[0]);
        const float d1 = (t[4] - t[2]) * (y - t[3]) - (t[5] - t[3]) * (x - t[2]);
        const float d2 = (t[0] - t[4]) * (y - t[5]) - (t[1] - t[5]) * (x - t[4]);
        if ((d0 >= 0.0f && d1 >= 0.0f && d2 >= 0.0f) || (d0 <= 0.0f && d1 <= 0.0f && d2 <= 0.0f)) return true;
    }
    return false;
}
bool covered(float x, float y) {
    for (const Cover &c : g_cover)
        if (inside(c, x, y)) return true;
    return false;
}

}  // namespace

// (the lead, 2026-12-16: "tunnels do not have snow inside them") Alpine's road tunnels have a road texture of their own (W_ROADTUNNEL, none); its mine is
// built of gravel road, planks and beams that also lie outdoors: those of its models are bare. The game's own area (the cover's, "Mine01"), by a world
// model's middle; the grass and the cliffs over the mine are other models and names
bool in_the_mine(const char *texture, float x, float y) {
    if (kind() != 2) return false;
    bool mine = false;
    for (const char *p : {"RD_GRAVEL", "RD_WOOD", "WOOD_BEAM", "MINE_BEAM", "MINE_WOOD", "BARN2", "CABIN_RAILING", "CEMENT_WALL1TOP"}) mine = mine || std::strncmp(texture, p, std::strlen(p)) == 0;
    if (!mine) return false;
    cover_frame();
    for (const Cover &c : g_cover)
        if (c.mine && inside(c, x, y)) return true;
    return false;
}

int particle(const char *texture) {
    if (kind() != 2 || !native::modern_mode::on()) return kNone;
    for (const char *p : {"XETT_LEAVES", "XETT_MULCH", "XETT_GRASS"})
        if (std::strncmp(texture, p, std::strlen(p)) == 0) return kFrost;
    for (const char *p : {"XETT_SAND", "XETT_GRAVEL", "DUSTA_CS", "DEBRISA"})
        if (std::strncmp(texture, p, std::strlen(p)) == 0) return kPowder;
    for (const char *p : {"SMOKE_CS", "SMOKEB_CS", "GENERICA_CS", "SMOKE0"})
        if (std::strncmp(texture, p, std::strlen(p)) == 0) return -1;  // (shared with the tyres' smoke and the water: the colour says)
    return std::strcmp(texture, "SMOKE") == 0 ? -1 : kNone;
}
void particle_colour(std::uint8_t &r, std::uint8_t &g, std::uint8_t &b) {
    if (static_cast<int>(r) <= static_cast<int>(b) + 8) return;
    const float top = std::min(128.0f, static_cast<float>(std::max({r, g, b})) * 1.25f + 12.0f);
    r = static_cast<std::uint8_t>(top * 0.93f), g = static_cast<std::uint8_t>(top * 0.95f), b = static_cast<std::uint8_t>(top);
}

bool on() { return kind() != 0 && native::modern_mode::on(); }

bool grade(std::array<float, 3> &light, std::array<float, 3> &ambient, std::array<float, 3> &world) {
    if (kind() != 2 || !native::modern_mode::on()) return false;
    const auto parse = [](const char *name, std::array<float, 3> v) {
        if (const char *e = std::getenv(name)) std::sscanf(e, "%f,%f,%f", &v[0], &v[1], &v[2]);
        return v;
    };
    // (first values, to be set by the lead's eye: a low winter sun - less red, a little less green; the shade bluer)
    // (the lead, 2026-12-11: "the car's brightness is a bit much": the lit models' two - cars, drivers, wheels - x 0.82, from
    // 0.78, 0.88, 1.00 / 0.84, 0.93, 1.06; the prelit world's as it was)
    static const std::array<float, 3> l = parse("NFS_WINTER_LIGHT", {0.64f, 0.72f, 0.82f}), a = parse("NFS_WINTER_AMBIENT", {0.69f, 0.76f, 0.87f}),
                                      w = parse("NFS_WINTER_WORLD", {0.82f, 0.91f, 1.03f});
    light = l, ambient = a, world = w;
    return true;
}

// Snow on the world's textures, by name (National Forest's 267, NFS_WEATHER_TEXLOG=1 lists a track's): prefixes, the
// first match. NFS_WEATHER_COVER=0: none.
int surface(const char *name) {
    static const bool cover_on = [] { const char *v = std::getenv("NFS_WEATHER_COVER"); return !(v && *v == '0'); }();
    if (kind() != 2 || !cover_on || !native::modern_mode::on()) return kNone;
    struct Rule {
        const char *prefix;
        int surface;
    };
    static const Rule kRules[] = {
        // the road's edges: half road, half grass / mulch / dirt in one texture - snow on the half that is not road
        {"T_RD2GR", kShoulder}, {"T_RD2M", kShoulder}, {"T_RD2DIRT", kShoulder}, {"T_RDGTOD", kShoulder}, {"T_RD_MLCHGRS", kShoulder},
        {"T_MLCHTORD", kShoulder}, {"T_MLCHRDB", kShoulder},
        // the trees' and bridges' shadows laid over the ground (blended by their alpha): on white ground they read as dark
        // patches (the lead, 2026-12-11) and a snowfall's sky casts little - thinned (NFS_WEATHER_SHADOW, 0.35 of their alpha)
        {"SHADOW", kShadow},
        // the road itself (and the tunnel's stays as it is: no snow falls there)
        // (the lead, 2026-12-11: "snow up the road as well ... less snowy where cars pass through in a lane and more snowy
        // nearer to the shoulder or middle markings, keep in mind the different widths of roads") T_ROAD01-03 and
        // T_RD_ROUGH hold ONE LANE across their width - the centre line at the left edge, the shoulder's line at the right
        // (128 x 256) - so the snow is laid across the texture and every road, whatever its width, gets it lane by lane
        // the wet road and the wet dirt road (the lead's report of 01:03, "water makes the snow disappear?"): the road's
        // own texture again, its alpha low where a puddle lets the reflection drawn under it show (W_RDWATER02: one lane, as
        // T_ROAD; W_DIRTWATER: the dirt) - they lay over the snow as bare rectangles. Frozen and snowed over: covered as the
        // lane / the ground, and made opaque. (W_RDWATER_MASK, black, stays as it is. The SURFACE there is still the
        // game's water: weather never reaches the game's state.)
        {"W_RDWATER_MASK", kNone}, {"W_RDWATER", kWetLane}, {"W_DIRTWATER", kWetGround},
        {"D_ROADLINE", kRoad}, {"STARTLINE", kRoad}, {"W_POTHOLE", kRoad},
        // (the lead's reports of 01:03 - 01:06: "signboards, other parts of the road, bridge shoulders, railings (wood, bridge,
        // etc) need that snow treatment too") the hatched medians nobody drives on: deep; a road edge onto grass
        {"W_ROADSTRIPES", kMedian}, {"ST_RDAN", kMedian}, {"T_RDG2RD", kShoulder},
        // pavements, kerbs, the bridge's walkways and the car park: level, covered (by_slope, as the ground)
        {"CEMENTWALL", kDusted}, {"CEMENT", kGround}, {"PHNPAV", kGround}, {"ST_SIDEWALKBR", kGround}, {"ST_EDGESIDEWALK", kGround}, {"ST_MIDRD", kGround},
        {"SIDEWALK", kGround},
        // railings, fences, beams, posts, walls, the things standing about: snow on what faces up (by_slope), dust below
        {"W_WOOD", kDusted}, {"ST_WOOD", kDusted}, {"W_BRIDGEFENCE", kDusted}, {"D_BRIDGE", kDusted}, {"D_CROSSBEAM", kDusted}, {"RR_CHLINK", kDusted},
        {"COH_WALLCHAINLINK", kDusted}, {"W_STONEWALL", kDusted}, {"POLE", kDusted}, {"ST_METAL", kDusted}, {"LIGHTPOLEND", kDusted}, {"MAILBOX", kDusted},
        {"GARBAGE", kDusted}, {"PROPANE", kDusted}, {"CAMPERSIDE", kDusted}, {"ST_FRAMEBEHIND", kDusted}, {"BBMETAL", kDusted},
        // sign faces: a cap of snow along the top edge, a little frost over the rest (still readable)
        {"ST_BACKLARGESIGN", kSign}, {"ST_BACKSIGN", kSign}, {"ST_RANGERSSIGN", kSign}, {"ST_BIGSURSIGN", kSign}, {"ST_LUCIASIGN", kSign}, {"ST_35SIGN", kSign},
        {"ST_15FEETSIGN", kSign}, {"STOPSIGN", kSign}, {"SGNSPD", kSign}, {"COH_SIGN", kSign}, {"COH_CHEVRON", kSign}, {"BYARW", kSign}, {"BEAVER_SIGN", kSign},
        {"W_POINTSURSIGN", kSign}, {"W_EXITONLYSIGN", kSign}, {"W_JUNCYSIGN", kSign}, {"W_GASSIGN", kSign}, {"D_MAX25SIGN", kSign}, {"SIGNFIREEX", kSign},
        {"D_BBWALTONS", kSign}, {"T_ROAD", kLane}, {"T_RD_ROUGH", kLane}, {"T_RD2RD", kRoad}, {"ST_ROAD", kSideRoad} /* (the side roads: the whole road, 8 m, across the texture) */, {"T_STBRIDGE", kRoad},
        // the ground
        {"T_GRASS", kGround}, {"T_MULCH", kGround}, {"T_MLCH", kGround}, {"T_DT2", kGround}, {"T_G2MDIRT", kGround}, {"T_DIRTRD", kGround},
        {"ST_WALLGRASS", kGround}, {"W_GRNBUSHES", kGround} /* (the terrain sections' grass, despite its name) */, {"RIVERBED", kGround}, {"W_MULCBLND", kGround},
        // rock and banks (the lead: "the rocks need to be 'covered' in snow, they look like white cotton balls", then
        // "snow falls from top to bottom not at the sun's angle"): with the ground and the dusted things, by_slope
        {"D_TERRAIN", kRock}, {"W_DIRTBANK", kRock}, {"W_MOUNTBLND", kRock}, {"W_MOUNTVERS", kRock}, {"D_STONEFENCE", kRock},
        // trees, bushes, the far tree lines and mountains: frost on what is bright
        {"BRANCH", kFoliage}, {"XT_PINES", kFoliage}, {"XT_REDWL", kFoliage}, {"TREELINE", kFoliage}, {"T_TREETOP", kFoliage}, {"W_BUSH", kFoliage},
        {"M_SHRUBBERY", kFoliage}, {"T_SHRUB", kFoliage}, {"D_FERNLOW", kFoliage}, {"ST_SIDETREE", kFoliage},
        {"W_PLANTWALL", kFoliage}, {"W_MOUNTBKG", kFoliage},
        // things snow settles on a little: stumps, logs, roofs, stone fences
        // Parklands' buildings and what stands about (the lead's F9s of 2026-12-16: "Structures seems to be missing the snow treatment", the lighthouse, the saw
        // mill, the barriers across the roads); the mill's belt and its wheels (W_MILLBELT, W_MILL4) stay: "there is an animated belt drive, leave it alone"
        {"W_MILLBELT", kNone}, {"W_MILL4", kNone}, {"W_MILL", kWall}, {"ST_REDSHNGLES", kWall}, {"ST_SIDEHOUSE", kWall}, {"ST_FRONTHOUSE", kWall}, {"ST_BCKHSEWALL", kWall},
        {"ST_WHSTUCCO", kWall}, {"ST_WHBRCK", kWall}, {"ST_FACADELIGHTHOUSE", kWall}, {"ST_LIGHTHOUSE", kWall}, {"ST_WINLIGHTH", kWall}, {"ST_REDMETAL", kWall}, {"ST_WASHROOM", kWall},
        {"ST_GREENDOOR", kWall}, {"ST_SMDOOR", kWall}, {"ST_TENT", kWall}, {"ST_TANKER", kWall}, {"ST_ORBLACK", kWall}, {"ST_OVERPASS", kWall}, {"ST_PIPESBRIDGE", kWall}, {"ST_BEAM", kWall},
        {"ST_NEWCONCRETEWALL", kWall}, {"ST_CONCRETEPOL", kWall}, {"ST_FRTPILON", kWall}, {"ST_SIDEPILON", kWall}, {"ST_SIDECONCRETE", kWall}, {"ST_SQUAREBLOCK", kWall}, {"ST_POST", kWall}, {"ST_BORNE", kWall},
        {"ST_GRAILPOST", kWall}, {"ST_BUMPER", kWall}, {"ST_WALLYEL", kWall}, {"ST_BARTRANS", kWall}, {"W_WALLSTONE", kWall}, {"COH_WALLGIRDER", kWall}, {"COH_WALLROUND", kWall},
        {"COH_WALLSTONE", kWall}, {"D_STEELCARGO", kWall}, {"D_BARREL", kWall}, {"D_T11TUNENTRANCE", kWall}, {"SMLBLK", kWall}, {"LOGTRUCK", kWall}, {"W_FIRETRUCK", kWall}, {"G_WALLVINE", kWall},
        {"LIGHTHOUSESIGN", kSign}, {"ST_LEAVES", kFoliage}, {"D_FERN", kFoliage}, {"CMNT2MLCH", kGround}, {"SIDEWLKTOMLCH", kGround}, {"TRACK_BARRIER_FRAME", kFrost},
        // ---- Alpine (2026-12-16: tracks 81 - 83; its 299 textures share only a few names with Parklands') ----
        // its roads hold one lane across as T_ROAD (the centre line at the left edge, the shoulder's line at the right); the puddles as W_RDWATER
        {"RD_PUDDLE_MASK", kNone}, {"RD_PUDDLE2_MASK", kNone}, {"RD_PUDDLE", kWetLane}, {"RD_MID", kLane}, {"RD_BRIDGEMD", kLane},
        {"RD_PARK", kRoad}, {"RD_SHLDRBRIDGE", kRoad}, {"RD_WOOD", kRoad} /* (bare in the mine: in_the_mine) */, {"RD_SHLDGVBLD", kShoulder}, {"RD_SHLDR1_TUNNELBLD", kShoulder},
        {"RD_SHLDRDRK_TUNNEL2", kShoulder}, /* (RD_SHLDR1 / 2 / DRK_TUNNEL: shoulders outdoors despite the name, none of it in a tunnel) */
        // ground (its shoulders are grass, leaves and dirt to the edge: no road in them), dirt and gravel roads
        {"RD_SHLDR", kGround}, {"RD_DIRT", kGround}, {"RD_GRAVEL", kGround}, {"GRASS01", kGround}, {"GRASSDRK", kGround}, {"GRASS_DRTSPOT", kGround},
        {"GRSLT", kGround}, {"DRT", kGround}, {"FOREST_FLR", kGround}, {"WALKWAY1", kGround},
        {"CLIFF", kRock}, {"ROKBIRM", kRock}, {"RBIRM", kRock},
        {"EVERGREEN", kFoliage}, {"TWLLEVERGREEN", kFoliage}, {"TWALLEVERGREEN", kFoliage}, {"1_", kFoliage}, {"2_", kFoliage}, {"3_", kFoliage}, {"4_", kFoliage},
        {"5_", kFoliage}, {"TREE_BIRCHBRANCH", kFoliage}, {"TREE_BIRCHMAPLE", kFoliage}, {"REDTREE", kFoliage}, {"SHRUB_TREE", kFoliage}, {"BUSH", kFoliage},
        {"IVY", kFoliage}, {"FLOWER0", kFoliage}, {"CATTAILS", kFoliage}, {"GRASS_SMALL", kFoliage}, {"GRASSEND", kFoliage},
        {"GRASSINGLE", kFoliage}, {"GRASSMID", kFoliage}, {"HORIZON", kFoliage}, {"ROCKYS", kFoliage},
        {"SIGN_", kSign}, {"SIGNS_", kSign}, {"CABIN_SIGN", kSign}, {"RESTSIGN", kSign}, {"MONUMENT_SIGN", kSign}, {"BAIT_SIGN", kSign},
        {"STONE_COBBLE", kDusted}, {"STONERAIL", kDusted}, {"MINE_BEAM", kWall}, {"MINE_WOOD", kWall} /* (bridges too; bare in the mine) */, {"WOOD_BEAM", kWall}, {"WOOD", kDusted}, {"LOG1A", kNone} /* (the mine's) */, {"LOG1", kDusted}, {"CABIN_", kWall}, {"BARN2", kWall}, {"GUARD_RAIL", kDusted},
        {"HANDRAILING", kDusted}, {"SILO", kDusted}, {"TOWER", kDusted}, {"HAY", kDusted}, {"T4_STRAW", kDusted}, {"RESTROOM_", kWall}, {"BAIT_", kWall},
        {"DAM_BUILD", kWall}, {"BRIDGE2BEAM", kWall}, {"FIRE_LOG", kDusted}, {"CAMPFIRE", kDusted}, {"TUNNELENTRANCE", kWall}, {"TUNNEL2A", kWall}, {"TUNNEL2F", kWall}, {"TUNNEL3D", kWall}, {"TUNNEL3F", kWall} /* (portals, overpasses and bridge walls outdoors; TUNNEL3C: ceilings too, none) */,
        {"D_STUMP", kDusted}, {"STUMPWMOSS", kDusted}, {"W_LOGS", kDusted}, {"ST_LOGRENDERED", kDusted}, {"ST_SHNGLESW", kDusted},
        {"COH_BARK", kDusted}, {"D_WOODBARREL", kDusted}, {"PLANKS", kDusted},
    };
    for (const Rule &r : kRules)
        if (std::strncmp(name, r.prefix, std::strlen(r.prefix)) == 0) return r.surface;
    // the cars (the lead, 2026-12-11: "the tire texture, we could add snow into the grooves of the tire and a little snow
    // shading to the rest of the rubber, for the car body ... a little snow layer too"): TIRE is every car's tread,
    // <CAR>_TIRE its side wall and rim, <CAR>_SKIN<n> its paint. NFS_WEATHER_CARS=0: the cars as they are.
    static const bool cars = [] { const char *v = std::getenv("NFS_WEATHER_CARS"); return !(v && *v == '0'); }();
    if (cars) {
        const std::size_t n = std::strlen(name);
        if (std::strcmp(name, "TIRE") == 0) return kTyre;
        if (n > 5 && std::strcmp(name + n - 5, "_TIRE") == 0) return kTyreSide;
        if (std::strstr(name, "_SKIN")) return kCarBody;
    }
    return kNone;
}

namespace {
// a noise over a texture that tiles with it (period_x x period_y cells), 0..1
float tile_noise(float x, float y, int period_x, int period_y) {
    const auto at = [&](int cx, int cy) {
        std::uint32_t h = static_cast<std::uint32_t>(((cx % period_x) + period_x) % period_x) * 374761393u + static_cast<std::uint32_t>(((cy % period_y) + period_y) % period_y) * 668265263u;
        h = (h ^ (h >> 13)) * 1274126177u;
        return static_cast<float>((h ^ (h >> 16)) & 0xFFFFu) / 65535.0f;
    };
    const int cx = static_cast<int>(std::floor(x)), cy = static_cast<int>(std::floor(y));
    float fx = x - static_cast<float>(cx), fy = y - static_cast<float>(cy);
    fx = fx * fx * (3.0f - 2.0f * fx), fy = fy * fy * (3.0f - 2.0f * fy);
    return (at(cx, cy) * (1.0f - fx) + at(cx + 1, cy) * fx) * (1.0f - fy) + (at(cx, cy + 1) * (1.0f - fx) + at(cx + 1, cy + 1) * fx) * fy;
}
}

void cover(int asked, std::uint8_t *rgba, int width, int height) {
    const bool wet = asked == kWetLane || asked == kWetGround;
    const int surface = asked == kWetLane ? kLane : asked == kWetGround ? kGround : asked == kSignTurned ? kSign : asked;
    const std::size_t texels = static_cast<std::size_t>(std::max(width, 0)) * static_cast<std::size_t>(std::max(height, 0));
    // fresh snow: near white, a little blue; it keeps some of the texel's own light and dark so the ground has a grain
    constexpr float kSnow[3] = {236.0f, 241.0f, 250.0f};
    float mean = 0.0f;  // (kRock) the texture's average light
    if ((surface == kRock || surface == kTyre) && texels) {
        double sum = 0.0;
        for (std::size_t i = 0; i < texels; ++i) sum += 0.299 * rgba[i * 4] + 0.587 * rgba[i * 4 + 1] + 0.114 * rgba[i * 4 + 2];
        mean = static_cast<float>(sum / (255.0 * static_cast<double>(texels)));
    }
    // (kLane) what runs down each edge of the lane: a line's texels are lighter than the asphalt. A yellow line is the road's
    // centre and a solid white one its shoulder (deep banks); a dashed white one divides two lanes cars cross between (a
    // low ridge); no line, the next lane carries on (none) - so a four-lane bridge is not banked at every lane (the lead's
    // reports of 01:05 / 01:06: it read as corrugated)
    float lane_bank[2] = {0.9f, 0.9f};
    if (surface == kLane && width >= 16 && height >= 8) {
        double sum = 0.0;
        for (std::size_t i = 0; i < texels; ++i) sum += 0.299 * rgba[i * 4] + 0.587 * rgba[i * 4 + 1] + 0.114 * rgba[i * 4 + 2];
        const float asphalt = static_cast<float>(sum / static_cast<double>(texels));
        for (int side = 0; side < 2; ++side) {
            const int x0 = side == 0 ? 0 : width - std::max(2, width / 10), x1 = side == 0 ? std::max(2, width / 14) : width;
            int rows = 0;
            long warm = 0, lit = 0;
            for (int y = 0; y < height; ++y) {
                bool line = false;
                for (int x = x0; x < x1; ++x) {
                    const std::uint8_t *c = rgba + (static_cast<std::size_t>(y) * width + x) * 4;
                    if (0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2] > asphalt + 22.0f) line = true, warm += c[0] - c[2], ++lit;
                }
                rows += line;
            }
            const float share = static_cast<float>(rows) / static_cast<float>(height);
            const bool yellow = lit > 0 && warm / lit > 18;
            lane_bank[side] = share < 0.06f ? 0.0f : yellow ? 0.85f : share > 0.7f ? 0.9f : 0.42f;
        }
    }
    // (Alpine's RD_MID_LEAF1 / 2, RD_PUDDLE2; the lead, 2026-12-16: "the leaves will be there, just snowy") fallen leaves heaped along a lane's outer
    // edge (Parklands' lanes: at most 0.23 of it that warm - a yellow line): shoulders with snow between the leaves, a dusting on them
    bool leafy = false;
    if (surface == kLane && width >= 16 && height >= 8) {
        long leaves = 0, seen = 0;
        for (int y = 0; y < height; ++y)
            for (int x = width - width / 6; x < width; ++x, ++seen) leaves += rgba[(static_cast<std::size_t>(y) * width + x) * 4] > rgba[(static_cast<std::size_t>(y) * width + x) * 4 + 2] + 24;
        leafy = leaves * 5 > seen * 3;
        if (leafy) lane_bank[0] = lane_bank[1] = 0.9f;
    }
    for (std::size_t i = 0; i < texels; ++i) {
        std::uint8_t *c = rgba + i * 4;
        const float r = c[0], g = c[1], b = c[2];
        const float hi = std::max({r, g, b}), lo = std::min({r, g, b});
        const float light = (0.299f * r + 0.587f * g + 0.114f * b) / 255.0f, colour = hi > 0.0f ? (hi - lo) / hi : 0.0f;
        float k = 0.0f, grain = 0.78f + 0.22f * std::min(1.0f, light * 2.2f);
        switch (surface) {
        case kGround: k = 0.86f; break;
        // a tyre's tread: the grooves (its darker texels) packed with snow, the blocks' faces a thin shade; its side wall
        // and rim: a thin shade on the rubber (the dark texels), the rim's metal left
        case kTyre: k = 0.12f + 0.74f * std::clamp((mean * 0.92f - light) / (0.30f * mean + 0.02f), 0.0f, 1.0f); break;
        // (the lead, 2026-12-11: "lets do the rims as well? Just a light effect") the rim's metal (the lighter texels): a
        // light frost, in specks (a noise that tiles with the texture)
        case kTyreSide: {
            const int x = static_cast<int>(i % static_cast<std::size_t>(std::max(width, 1))), y = static_cast<int>(i / static_cast<std::size_t>(std::max(width, 1)));
            const float rubber = std::clamp((0.42f - light) / 0.20f, 0.0f, 1.0f);
            const float frost = tile_noise(static_cast<float>(x) * 16.0f / static_cast<float>(std::max(width, 1)), static_cast<float>(y) * 16.0f / static_cast<float>(std::max(height, 1)), 16, 16);
            k = 0.16f * rubber + (1.0f - rubber) * (0.10f + 0.16f * std::clamp((frost - 0.35f) / 0.4f, 0.0f, 1.0f));
            break;
        }
        // the road's edge textures: asphalt (dark, a little blue) along one side, grass / mulch / gravel (warmer, lighter)
        // over the rest. The ground part is covered as the shaders cover level ground (snow_texel: the same white and
        // grain, so the two meet without a seam - the lead's reports of 00:46, pale olive patches at the lay-bys where
        // the old rule, by how coloured a texel is, half covered grey gravel); the asphalt gets the lane's edge snow
        case kShoulder: {
            const float warm = (r - b) / 255.0f + (light - 0.20f) * 0.30f;
            const float t = std::clamp((warm + 0.02f) / 0.08f, 0.0f, 1.0f);
            k = 0.62f + (0.92f - 0.62f) * t * t * (3.0f - 2.0f * t);
            grain = 0.86f + 0.14f * std::min(1.0f, light * 2.2f);
            break;
        }
        case kLane: {
            const float u = width > 1 ? static_cast<float>(i % static_cast<std::size_t>(width)) / static_cast<float>(width - 1) : 0.0f;
            const float x = static_cast<float>(i % static_cast<std::size_t>(width)), y = static_cast<float>(i / static_cast<std::size_t>(width));
            const float n = 0.6f * tile_noise(x / 16.0f, y / 16.0f, std::max(1, width / 16), std::max(1, height / 16)) +
                            0.4f * tile_noise(x / 4.0f, y / 4.0f, std::max(1, width / 4), std::max(1, height / 4));
            const auto ease = [](float v) { v = std::clamp(v, 0.0f, 1.0f); return v * v * (3.0f - 2.0f * v); };
            // the banks: along the centre line (left) and the shoulder (right), their edges ragged by the noise
            const float bank = std::max(lane_bank[0] * ease(1.0f - (u + (n - 0.5f) * 0.10f) / 0.17f), lane_bank[1] * ease((u + (n - 0.5f) * 0.10f - 0.76f) / 0.17f)) / 0.9f;
            // the lane between: packed thin, nearly bare in the two wheel tracks, a little more on the crown between them
            const auto bump = [](float v, float at, float wide) { const float d = (v - at) / wide; return std::exp(-d * d); };
            const float tracks = std::max(bump(u, 0.31f, 0.085f), bump(u, 0.67f, 0.085f));
            const float lane = (0.30f + 0.16f * bump(u, 0.49f, 0.07f)) * (1.0f - 0.88f * tracks) * (0.55f + 0.9f * n);
            k = std::clamp(lane + (0.90f - lane) * bank, 0.0f, 0.92f);
            if (leafy && r > b + 20.0f) {  // (dusted in the lane, all but buried where the lane meets the shoulder: no seam)
                const float edge = ease((u - 0.74f) / 0.24f);
                k = std::min(k, (0.42f + 0.35f * n) * (1.0f - edge) + 0.88f * edge);
            }
            grain = 0.84f + 0.16f * std::min(1.0f, light * 3.0f);
            break;
        }
        // (the lead, 2026-12-16: "roads that use it can have the same 'tire marks' treatment") a whole side road across the texture, 8 m, no lines: two lanes,
        // a pair of wheel tracks in each, thin snow on the crown, its edges up to the shoulders' snow
        case kSideRoad: {
            const float u = width > 1 ? static_cast<float>(i % static_cast<std::size_t>(width)) / static_cast<float>(width - 1) : 0.0f;
            const float x = static_cast<float>(i % static_cast<std::size_t>(width)), y = static_cast<float>(i / static_cast<std::size_t>(width));
            const float n = 0.6f * tile_noise(x / 8.0f, y / 16.0f, std::max(1, width / 8), std::max(1, height / 16)) +
                            0.4f * tile_noise(x / 2.0f, y / 4.0f, std::max(1, width / 2), std::max(1, height / 4));
            const auto ease = [](float v) { v = std::clamp(v, 0.0f, 1.0f); return v * v * (3.0f - 2.0f * v); };
            const auto bump = [](float v, float at, float wide) { const float d = (v - at) / wide; return std::exp(-d * d); };
            const float w = u + (n - 0.5f) * 0.03f;
            const float tracks = std::max({bump(w, 0.17f, 0.045f), bump(w, 0.37f, 0.045f), bump(w, 0.63f, 0.045f), bump(w, 0.83f, 0.045f)});
            const float bank = std::max(ease(1.0f - w / 0.09f), ease((w - 0.91f) / 0.09f));
            const float lane = (0.42f + 0.22f * bump(w, 0.5f, 0.06f)) * (1.0f - 0.85f * tracks) * (0.6f + 0.8f * n);
            k = std::clamp(lane + (0.90f - lane) * bank, 0.0f, 0.92f);
            grain = 0.84f + 0.16f * std::min(1.0f, light * 3.0f);
            break;
        }
        case kWall: {  // blown on: a thin frost in patches, the colour still there
            const float x = static_cast<float>(i % static_cast<std::size_t>(width)), y = static_cast<float>(i / static_cast<std::size_t>(width));
            k = 0.10f + 0.30f * tile_noise(x / 12.0f, y / 12.0f, std::max(1, width / 12), std::max(1, height / 12)) * (0.4f + std::min(1.0f, light * 1.6f));
            grain = 0.90f;
            break;
        }
        case kFrost: {  // a leaf flying: snow on it in specks, its colour through it
            const float x = static_cast<float>(i % static_cast<std::size_t>(width)), y = static_cast<float>(i / static_cast<std::size_t>(width));
            k = 0.26f + 0.48f * tile_noise(x / 2.0f, y / 2.0f, std::max(1, width / 2), std::max(1, height / 2));
            grain = 0.90f;
            break;
        }
        case kPowder: k = 0.94f, grain = 0.90f + 0.10f * std::min(1.0f, light * 2.2f); break;
        case kFoliage: {
            // (the lead, 2026-12-11: "more snowyness along the foliage ... more at the top then smoothly decrease the
            // addition to the bottom") frost on what is bright, and snow settled over all of it towards the texture's top
            // (a whole tree's crown, a branch card's upper side), eased out to none at its bottom
            const float row = height > 1 ? static_cast<float>(i / static_cast<std::size_t>(width)) / static_cast<float>(height - 1) : 0.0f;
            const float top = 1.0f - row, g = top * top * (3.0f - 2.0f * top);
            k = std::min(0.93f, 0.46f * g + 0.78f * std::clamp((light - 0.06f) / 0.30f, 0.0f, 1.0f) * (0.45f + 0.55f * g));
            grain = 0.84f + 0.16f * std::min(1.0f, light * 2.2f);
            break;
        }
        case kMedian: {
            const float x = static_cast<float>(i % static_cast<std::size_t>(width)), y = static_cast<float>(i / static_cast<std::size_t>(width));
            k = 0.66f + 0.22f * tile_noise(x / 16.0f, y / 16.0f, std::max(1, width / 16), std::max(1, height / 16));
            grain = 0.86f + 0.14f * std::min(1.0f, light * 2.2f);
            break;
        }
        case kSign: {
            const float x = static_cast<float>(i % static_cast<std::size_t>(width)), row = height > 1 ? static_cast<float>(i / static_cast<std::size_t>(width)) / static_cast<float>(height - 1) : 0.0f;
            const float edge = 0.07f + 0.07f * tile_noise(x / 6.0f, 0.0f, std::max(1, width / 6), 1);  // the cap's ragged lower edge
            k = std::max(0.9f * std::clamp((edge - (asked == kSignTurned ? 1.0f - row : row)) / 0.03f + 0.5f, 0.0f, 1.0f), 0.10f + 0.10f * tile_noise(x / 3.0f, row * static_cast<float>(height) / 3.0f, std::max(1, width / 3), std::max(1, height / 3)));
            grain = 0.9f;
            break;
        }
        case kRoad: {  // asphalt with no lane in it (joins, the bridge's deck, a side road): thin packed snow, patchy
            const float x = static_cast<float>(i % static_cast<std::size_t>(width)), y = static_cast<float>(i / static_cast<std::size_t>(width));
            k = 0.16f + 0.26f * tile_noise(x / 16.0f, y / 16.0f, std::max(1, width / 16), std::max(1, height / 16));
            grain = 0.84f + 0.16f * std::min(1.0f, light * 3.0f);
            break;
        }
        case kDusted: k = 0.38f * std::clamp((light - 0.08f) / 0.40f, 0.0f, 1.0f); break;
        case kRock: {
            const float t = std::clamp((light - mean * 1.02f) / (0.22f * mean + 0.03f), 0.0f, 1.0f);
            k = 0.06f + 0.86f * t * t * (3.0f - 2.0f * t);
            break;
        }
        // (the lead, 2026-12-11: "the wiper is green") the release's wiper models (<CAR>_WIPER_LEFT / _RIGHT) name a texture
        // its packs do not hold, so the game hands them its DEFAULTTEXTURE; nobody saw them: only a splash ran them. Rubber
        // and a painted arm: near black (compose.cpp split_strips asks for it by the model's name)
        case kWiper: c[0] = 20, c[1] = 20, c[2] = 23; continue;
        case kShadow: {
            static const float keep = env_float("NFS_WEATHER_SHADOW", 0.35f, 0.0f, 1.0f);
            c[3] = static_cast<std::uint8_t>(static_cast<float>(c[3]) * keep + 0.5f);
            continue;
        }
        default: return;
        }
        c[0] = static_cast<std::uint8_t>(r + (kSnow[0] * grain - r) * k + 0.5f);
        c[1] = static_cast<std::uint8_t>(g + (kSnow[1] * grain - g) * k + 0.5f);
        c[2] = static_cast<std::uint8_t>(b + (kSnow[2] * grain - b) * k + 0.5f);
        if (wet) c[3] = 255;
    }
}

// The release's foggiest region (all its tracks' WeatherRegions read, chunk 0x34250): FOG<MIST>01 on route 26 -
// Intensity 0.99, FogColour 0xFFBEA5A0 (R 0xA0, G 0xA5, B 0xBE), FogStart 0 (next: FOG<SANDSTORM>01 0.85, the mines and
// caverns 0.5, a FOG<MAIN> 0.12 - 0.4). Snow: one and a half times that (NFS_WEATHER_FOG=<intensity>, 0: the track's own fog).
void game_tick() {
    if (!on()) return;
    // (the lead, 2026-12-11: "turn on the wipers") every car's wipers run in a storm: Car::WiperState (beta +0x840, release
    // +0x844) non-zero is the game's own "wipers on" - read only by CarRenderInfo::Render (the WIPER_LEFT / WIPER_RIGHT
    // models' rigid animation, started at WiperOnTime, beta +0x838 / release +0x83C) and by Car::TurnWipersOnForDuration
    // (the splash's timed wipe, which leaves a set state alone). The world's car list as below. NFS_WEATHER_WIPERS=0: off.
    static const bool wipers = [] { const char *e = std::getenv("NFS_WEATHER_WIPERS"); return !(e && *e == '0'); }();
    if (const std::uint32_t world = wipers && guest::rd<std::uint32_t>(game::InGameFlag) ? guest::rd<std::uint32_t>(game::pCurrentWorld) : 0u) {
        std::uint32_t car = guest::rd<std::uint32_t>(world);
        for (int n = 0; n < 128 && car && car != world; ++n, car = guest::rd<std::uint32_t>(car))
            if (guest::rd<std::uint32_t>(car + 0x844u) == 0u) ps2::st32(car + 0x844u, 1u);
    }
    if (kind() != 2) return;
    // (the lead, 2026-12-11: "turn on the lights") the cars' lamps lit in the snow: the track's TimeOfDay (CurrentTrackInfo
    // +0x44; 0 3 pm, 1 overcast, 2 sunset, 3 night) raised to sunset, as night.cpp raises its tracks' to night - the game
    // then lights its head lamps and tail glows (and the RT beams go by the same number). NFS_WEATHER_LAMPS=0: left alone.
    static const bool lamps = [] { const char *e = std::getenv("NFS_WEATHER_LAMPS"); return !(e && *e == '0'); }();
    if (const std::uint32_t info = lamps ? guest::rd<std::uint32_t>(game::CurrentTrackInfo) : 0u; info && guest::rd<std::int16_t>(info + 0x44u) < 2) {
        std::fprintf(stderr, "[weather] the track's time of day %d raised to 2 (sunset): the lamps on\n", static_cast<int>(guest::rd<std::int16_t>(info + 0x44u)));
        ps2::st16(info + 0x44u, 2);
    }
    static const float fog = env_float("NFS_WEATHER_FOG", 0.0f, 0.0f, 8.0f);  // (the lead, 2026-12-11 01:40: "put the fog to the game's default": 0, the track's own; a value overrides)  // (the lead, later: "from 2x to 50% more than stock")
    if (fog <= 0.0f) return;
    if (guest::rd<std::uint32_t>(game::WeatherUseTweakerValues) == 1u && guest::rd<float>(game::WeatherFog) == fog) return;
    ps2::st32(game::WeatherFog, std::bit_cast<std::uint32_t>(fog));
    ps2::st32(game::WeatherFogStart, std::bit_cast<std::uint32_t>(0.0f));
    // (the lead, after looking: "the fog doesnt feel real, it needs to feel like christmas") the mist's blue-grey read as
    // murk: a snowfall's haze is the colour of the snow in the air - near white (NFS_WEATHER_FOG_COLOUR=r,g,b)
    static const std::array<int, 3> colour = [] {
        std::array<int, 3> c{218, 226, 238};
        if (const char *e = std::getenv("NFS_WEATHER_FOG_COLOUR")) std::sscanf(e, "%d,%d,%d", &c[0], &c[1], &c[2]);
        return c;
    }();
    ps2::st32(game::WeatherFogColourR, static_cast<std::uint32_t>(colour[0]) & 0xFFu);
    ps2::st32(game::WeatherFogColourG, static_cast<std::uint32_t>(colour[1]) & 0xFFu);
    ps2::st32(game::WeatherFogColourB, static_cast<std::uint32_t>(colour[2]) & 0xFFu);
    ps2::st32(game::WeatherUseTweakerValues, 1u);
}

namespace {
// Snow thrown up by the tyres. Wheels: the tyre models' positions as each frame drew them (several views draw the same
// wheel: one entry within 0.05). A wheel's speed: its place against the nearest wheel of the frame before. The spray is the
// port's own (the alpha has none for snow): puffs from under each wheel that moves at all (over NFS_WEATHER_SPRAY_FROM, 1 m/s - the lead: "always ... no matter what": any surface, any car), more
// the faster, dragged along a little, thrown up and out, falling and fading over 0.35 - 0.8 s.
// NFS_WEATHER_SPRAY=<0..4> the amount (1; 0 none).
struct Wheels {
    std::uint64_t frame = ~0ull;
    std::vector<std::array<float, 3>> now, done, before;  // this frame's so far, the last whole frame's, the one before
};
struct Puff {
    float position[3], velocity[3];
    float life, whole;  // seconds left, of
    float size;
};
Wheels g_wheels;
std::vector<Puff> g_puffs;
std::uint64_t g_puff_frame = ~0ull;
std::uint32_t g_puff_seed = 0x9E3779B9u;

void wheels_frame() {
    const std::uint64_t frame = ps2::frame_count();
    if (g_wheels.frame == frame) return;
    g_wheels.frame = frame;
    g_wheels.before = std::move(g_wheels.done), g_wheels.done = std::move(g_wheels.now), g_wheels.now.clear();
}

void step_puffs() {
    const std::uint64_t frame = ps2::frame_count();
    if (g_puff_frame == frame) return;
    g_puff_frame = frame;
    wheels_frame();
    static const float amount = env_float("NFS_WEATHER_SPRAY", 1.0f, 0.0f, 4.0f), from = env_float("NFS_WEATHER_SPRAY_FROM", 1.0f, 0.0f, 100.0f);
    const float dt = std::clamp(guest::rd<float>(game::RealTimeElapsed), 0.0f, 0.1f);
    if (dt <= 0.0f) return;  // paused: they hang
    for (Puff &p : g_puffs) {
        p.life -= dt;
        // (the lead: "a bit more vertical up near the end of the particle's cycle, just a bit") the fall eases off and the
        // last 40 % of its life drifts up
        const float aged = 1.0f - p.life / p.whole;
        p.velocity[2] += (aged > 0.6f ? 2.5f : -5.0f) * dt;
        const float drag = std::max(0.0f, 1.0f - 2.2f * dt);
        for (int k = 0; k < 3; ++k) p.velocity[k] *= drag, p.position[k] += p.velocity[k] * dt;
    }
    g_puffs.erase(std::remove_if(g_puffs.begin(), g_puffs.end(), [](const Puff &p) { return p.life <= 0.0f; }), g_puffs.end());
    if (amount <= 0.0f || kind() != 2) return;
    if (static const bool log = std::getenv("NFS_WEATHER_LOG") != nullptr; log && frame % 20 == 0)
        std::fprintf(stderr, "[weather] spray frame %llu: %zu puffs, %zu tyres, %zu before, dt %.4f\n", static_cast<unsigned long long>(frame), g_puffs.size(), g_wheels.done.size(), g_wheels.before.size(), static_cast<double>(dt));
    // the game's wheels: where each touches and on what (World's car list -> Car +0x24 movement mode 1 (physics), +0x30 its
    // PhysicsCar -> pWheel[4] +0x30 -> Wheel ContactPoint +0x130, Terrain +0x150)
    struct Ground {
        float at[3];
        bool off_road;
    };
    static std::vector<Ground> ground;
    ground.clear();
    if (const std::uint32_t world = guest::rd<std::uint32_t>(game::pCurrentWorld)) {
        std::uint32_t car = guest::rd<std::uint32_t>(world);
        for (int n = 0; n < 128 && car && car != world; ++n, car = guest::rd<std::uint32_t>(car)) {
            const std::uint32_t mode = guest::rd<std::uint32_t>(car + 0x24), mover = mode == 1u || mode == 4u ? guest::rd<std::uint32_t>(car + 0x30) : 0u;  // (1 PhysicsCar, 4 MellowMover - the AI's: both pWheel[4] at +0x30)
            if (static const bool log = std::getenv("NFS_WEATHER_LOG") != nullptr; log && frame % 120 == 0)
                std::fprintf(stderr, "[weather] car %d: movement mode %u\n", n, guest::rd<std::uint32_t>(car + 0x24));
            for (std::uint32_t k = 0; mover && k < 4; ++k) {
                const std::uint32_t wheel = guest::rd<std::uint32_t>(mover + 0x30u + 4u * k);
                if (!wheel) continue;
                const std::uint32_t t = guest::rd<std::uint32_t>(wheel + 0x150);
                // DIRT 2, DIRTROAD 3, GRASS 6, SAND 7, SNOW 8, the shoulders 9 - 11, GRASS_SHOULDER 22, leaves 23 / 24, MULCH 25 / 26
                const bool off = t == 2 || t == 3 || (t >= 6 && t <= 11) || (t >= 22 && t <= 26);
                ground.push_back({{guest::rd<float>(wheel + 0x130), guest::rd<float>(wheel + 0x134), guest::rd<float>(wheel + 0x138)}, off});
                if (static const bool log = std::getenv("NFS_WEATHER_LOG") != nullptr; log && frame % 120 == 0)
                    std::fprintf(stderr, "[weather] wheel %u of a car: contact %.2f %.2f %.2f terrain %u touching %d\n", k, static_cast<double>(ground.back().at[0]),
                                 static_cast<double>(ground.back().at[1]), static_cast<double>(ground.back().at[2]), t, static_cast<int>(guest::rd<std::uint8_t>(wheel + 0x155)));
            }
        }
    }
    for (const std::array<float, 3> &w : g_wheels.done) {
        if (static const bool log = std::getenv("NFS_WEATHER_LOG") != nullptr; log && frame % 120 == 0 && &w == &g_wheels.done.front())
            std::fprintf(stderr, "[weather] %zu tyres drawn, the first at %.2f %.2f %.2f; %zu wheels of the game\n", g_wheels.done.size(), static_cast<double>(w[0]), static_cast<double>(w[1]),
                         static_cast<double>(w[2]), ground.size());
        const std::array<float, 3> *was = nullptr;
        float best = 9.0f;  // (3 m: 108 m/s at 60 frames a second)
        for (const std::array<float, 3> &b : g_wheels.before) {
            const float d = (b[0] - w[0]) * (b[0] - w[0]) + (b[1] - w[1]) * (b[1] - w[1]) + (b[2] - w[2]) * (b[2] - w[2]);
            if (d < best) best = d, was = &b;
        }
        if (!was) continue;
        if (covered(w[0], w[1])) continue;  // (in a tunnel: no snow on the road to throw up)
        const float v[3] = {(w[0] - (*was)[0]) / dt, (w[1] - (*was)[1]) / dt, (w[2] - (*was)[2]) / dt};
        const float speed = std::sqrt(v[0] * v[0] + v[1] * v[1]);
        if (speed < from || speed > 120.0f) continue;
        // (the lead, 2026-12-11: "if i am off the road, the snow increases by 1.5x") the surface under the wheel: the game's own
        // answer, read from its nearest Wheel (ContactPoint, Terrain) - read only
        float off_road = 1.0f;
        {
            float nearest = 1.5f * 1.5f;
            for (const Ground &g : ground) {
                const float d = (g.at[0] - w[0]) * (g.at[0] - w[0]) + (g.at[1] - w[1]) * (g.at[1] - w[1]) + (g.at[2] - w[2]) * (g.at[2] - w[2]);
                if (d < nearest) nearest = d, off_road = g.off_road ? 1.5f : 1.0f;
            }
        }
        float n = std::min(4.0f, (speed - from) * 0.045f + 0.4f) * amount * off_road * dt * 60.0f;
        const float side[2] = {-v[1] / speed, v[0] / speed};
        for (; n > 0.0f && g_puffs.size() < 6000; n -= 1.0f) {
            if (n < 1.0f && random01(g_puff_seed) > n) break;
            Puff p;
            const float out = random01(g_puff_seed) * 2.0f - 1.0f, back = random01(g_puff_seed), lift = random01(g_puff_seed);
            p.position[0] = w[0] + side[0] * out * 0.10f - v[0] * dt * back;
            p.position[1] = w[1] + side[1] * out * 0.10f - v[1] * dt * back;
            p.position[2] = w[2] - 0.28f;  // under the hub, at the road
            p.velocity[0] = v[0] * 0.22f + side[0] * out * (0.6f + speed * 0.02f);
            p.velocity[1] = v[1] * 0.22f + side[1] * out * (0.6f + speed * 0.02f);
            p.velocity[2] = 0.8f + lift * (1.4f + speed * 0.035f);
            p.whole = p.life = 0.35f + 0.45f * random01(g_puff_seed);
            p.size = 0.26f + 0.10f * random01(g_puff_seed);  // (the lead: "medium near the tire and same elsewhere": one size for its whole life)
            g_puffs.push_back(p);
        }
    }
}

void puff_quads(const float right[3], const float up[3], std::vector<GpuDraw::PolyVertex> &out) {
    // (the lead: "looks blocky") a soft round puff: eight wedges from its middle (the alpha there) to a rim of none - four
    // quads, each the rim's i, i + 1, the middle, the rim's i + 2 (the strip's two triangles are two wedges)
    static const float rim[8][2] = {{1.0f, 0.0f}, {0.7071f, 0.7071f}, {0.0f, 1.0f}, {-0.7071f, 0.7071f}, {-1.0f, 0.0f}, {-0.7071f, -0.7071f}, {0.0f, -1.0f}, {0.7071f, -0.7071f}};
    out.reserve(out.size() + g_puffs.size() * 16);
    for (const Puff &p : g_puffs) {
        const float age = 1.0f - p.life / p.whole;  // 0 new .. 1 gone
        // (the lead: "make it diffuse in shape as well to the end") from half its life it spreads to 1.7 x and thins as it does
        const float spread = 1.0f + 0.7f * std::clamp((age - 0.5f) * 2.0f, 0.0f, 1.0f), size = p.size * spread;
        const std::uint8_t a = static_cast<std::uint8_t>(128.0f * (1.0f - age) * std::min(1.0f, age * 8.0f + 0.3f) / (spread * spread));  // (GS alpha: 0x80 = 1)
        const auto corner = [&](float x, float y, std::uint8_t alpha) {
            GpuDraw::PolyVertex v;
            v.x = p.position[0] + (right[0] * x + up[0] * y) * size, v.y = p.position[1] + (right[1] * x + up[1] * y) * size,
            v.z = p.position[2] + (right[2] * x + up[2] * y) * size;
            v.s = v.t = 0.5f;
            v.r = 0xC6, v.g = 0xCC, v.b = 0xD6, v.a = alpha;
            out.push_back(v);
        };
        for (int i = 0; i < 8; i += 2) {
            corner(rim[i][0], rim[i][1], 0), corner(rim[i + 1][0], rim[i + 1][1], 0), corner(0.0f, 0.0f, a), corner(rim[(i + 2) & 7][0], rim[(i + 2) & 7][1], 0);
        }
    }
}
}  // namespace

void wheel(const float position[3]) {
    if (kind() != 2 || !native::modern_mode::on()) return;
    wheels_frame();
    for (const std::array<float, 3> &w : g_wheels.now)
        if (std::fabs(w[0] - position[0]) + std::fabs(w[1] - position[1]) + std::fabs(w[2] - position[2]) < 0.05f) return;
    if (g_wheels.now.size() < 512) g_wheels.now.push_back({position[0], position[1], position[2]});
}

void quads(std::uint32_t view, const std::array<float, 16> &world_view, float fov_degrees, std::vector<GpuDraw::PolyVertex> &out) {
    if (!on() || !view) return;
    const std::int32_t id = guest::rd<std::int32_t>(view);
    if (id < 1 || id > 3) return;  // the players' views, as the alpha (not the mirror, the env map's faces)
    double pose[16];
    if (!camera_pose(world_view, pose)) return;
    const Settings &set = kind() == 2 ? kSnow : kRain;
    static const float amount = env_float("NFS_WEATHER_AMOUNT", 1.0f, 0.0f, 8.0f);
    static const float size = env_float("NFS_WEATHER_SIZE", 1.5f, 0.25f, 16.0f);
    const float right[3] = {static_cast<float>(pose[0]), static_cast<float>(pose[1]), static_cast<float>(pose[2])};
    const float up[3] = {static_cast<float>(pose[4]), static_cast<float>(pose[5]), static_cast<float>(pose[6])};
    const float forward[3] = {static_cast<float>(pose[8]), static_cast<float>(pose[9]), static_cast<float>(pose[10])};
    const float eye[3] = {static_cast<float>(pose[12]), static_cast<float>(pose[13]), static_cast<float>(pose[14])};
    const float fov = fov_degrees > 1.0f && fov_degrees < 170.0f ? fov_degrees : 60.0f;
    const float tan_half = std::tan(fov * 0.5f * 3.14159265f / 180.0f);

    Storm &s = g_storms[id];
    const std::size_t count = static_cast<std::size_t>(static_cast<float>(kAlphaCount) * amount);
    // the loop's time in the alpha's frames (1/60 s); a view drawn twice in a frame is stepped once
    const std::uint64_t frame = ps2::frame_count();
    float frames = 0.0f;
    if (s.frame != frame) {
        // (H145: `log` here was the C library's log(), always true - the line printed without NFS_WEATHER_LOG; the PS5's
        // headers refused it)
        if (static const bool log = std::getenv("NFS_WEATHER_LOG") != nullptr; log && s.started && frame - s.frame > 1) std::fprintf(stderr, "[weather] view %d: not drawn for %llu frames (to frame %llu)\n", id, static_cast<unsigned long long>(frame - s.frame - 1), static_cast<unsigned long long>(frame));
        s.frame = frame;
        frames = std::clamp(guest::rd<float>(game::RealTimeElapsed) * 60.0f, 0.0f, 4.0f);
    }
    // the camera's move since the last step, capped (settings +0x34 a frame); a cut (over 50 units) starts the storm anew
    float move[3] = {eye[0] - s.camera[0], eye[1] - s.camera[1], eye[2] - s.camera[2]};
    const float moved = std::sqrt(move[0] * move[0] + move[1] * move[1] + move[2] * move[2]);
    if (!s.started || moved > 50.0f || s.particles.size() != count) {
        s.particles.assign(count, Particle{{0, 0, 0}, 0.0f, 0.0f});
        s.started = true;
        move[0] = move[1] = move[2] = 0.0f;
    } else if (moved > set.camera_cap * std::max(frames, 1e-3f)) {
        const float k = set.camera_cap * frames / moved;
        for (float &m : move) m *= k;
    }
    // (the lead, 2026-12-11: "snow looks like streaks when you are moving fast") a flake's move against the camera in a
    // frame, the camera's whole move (not the capped one): its streak on the picture
    if (frames > 0.0f && s.started)
        for (int k = 0; k < 3; ++k) s.against[k] = moved > 50.0f ? 0.0f : set.velocity[k] - (eye[k] - s.camera[k]) / frames;
    if (frames > 0.0f) std::copy(eye, eye + 3, s.camera);
    // a frame's own move (the tail: where the head was one frame ago, whatever the loop's rate)
    const float per_frame = frames > 0.0f ? 1.0f / frames : 0.0f;
    const float step[3] = {set.velocity[0] * frames - move[0], set.velocity[1] * frames - move[1], set.velocity[2] * frames - move[2]};
    const std::uint8_t head[4] = {static_cast<std::uint8_t>(set.head), static_cast<std::uint8_t>(set.head >> 8), static_cast<std::uint8_t>(set.head >> 16), static_cast<std::uint8_t>(set.head >> 24)};
    const std::uint8_t tail[4] = {static_cast<std::uint8_t>(set.tail), static_cast<std::uint8_t>(set.tail >> 8), static_cast<std::uint8_t>(set.tail >> 16), static_cast<std::uint8_t>(set.tail >> 24)};
    cover_frame();
    step_puffs();
    puff_quads(right, up, out);  // (before the flakes: they fall in front)
    unsigned restarts = 0;
    out.reserve(out.size() + s.particles.size() * 12);
    for (Particle &p : s.particles) {
        float streak[3] = {0, 0, 0};
        bool alive = p.life > 0.0f;
        if (alive && frames > 0.0f) {
            const float d = p.amplitude * std::cos(random01(s.seed) * 6.2831853f) * frames;
            const float m[3] = {step[0] + d * set.drift[0], step[1] + d * set.drift[1], step[2]};
            for (int k = 0; k < 3; ++k) p.position[k] += m[k], streak[k] = m[k] * per_frame;
            p.life -= frames;
        }
        // in the view's cone: the alpha's eGetClipFlags; here the disc particles start on (twice the view's width), so
        // one near the screen's edge is not thrown away and made again every frame
        const float rel[3] = {p.position[0] - eye[0], p.position[1] - eye[1], p.position[2] - eye[2]};
        float depth = rel[0] * forward[0] + rel[1] * forward[1] + rel[2] * forward[2];
        float side = rel[0] * right[0] + rel[1] * right[1] + rel[2] * right[2], rise = rel[0] * up[0] + rel[1] * up[1] + rel[2] * up[2];
        alive = alive && p.life > 0.0f && depth > 0.25f && depth < kNear + kDepth + 8.0f && side * side + rise * rise < 4.0f * depth * depth * tan_half * tan_half * 1.1f;
        if (!alive) {
            ++restarts;
            p.life = static_cast<float>(set.life) + std::floor(random01(s.seed) * static_cast<float>(set.life_random));
            const float a = random01(s.seed), b = random01(s.seed);
            depth = kNear + b * kDepth;
            // (the alpha: a x the disc's radius - most of them near the middle of the screen. The lead, 2026-12-11: "could
            // it be lesser in the middle part of the screen": snow spread half way to even over the disc (a ^ 0.75; even is the root), and faded there, below)
            const float radius = (kind() == 2 ? std::pow(a, 0.75f) : a) * 2.0f * depth * tan_half, angle = random01(s.seed) * 6.2831853f;
            const float x = radius * std::cos(angle), y = radius * std::sin(angle);
            for (int k = 0; k < 3; ++k) p.position[k] = eye[k] + right[k] * x + up[k] * y + forward[k] * depth;
            side = x, rise = y;
            p.amplitude = random01(s.seed) * set.amplitude;
            streak[0] = streak[1] = streak[2] = 0.0f;
        }
        if (covered(p.position[0], p.position[1])) continue;  // (under a roof: none falls there; it lives on, unseen)
        // the quad: from the head back along the frame's move, `size` GS pixels (of the 640 across the view) wide
        const float half = std::max(depth, 0.25f) * tan_half * (size * 0.5f / 320.0f);
        float along[3] = {streak[0], streak[1], streak[2]};
        float length = std::sqrt(along[0] * along[0] + along[1] * along[1] + along[2] * along[2]);
        if (length < 1e-5f) along[0] = up[0], along[1] = up[1], along[2] = up[2], length = 0.0f;
        else for (float &v : along) v /= length;
        // across: at right angles to the streak and to the line of sight
        float across[3] = {along[1] * forward[2] - along[2] * forward[1], along[2] * forward[0] - along[0] * forward[2], along[0] * forward[1] - along[1] * forward[0]};
        const float across_length = std::sqrt(across[0] * across[0] + across[1] * across[1] + across[2] * across[2]);
        if (across_length < 1e-4f) across[0] = right[0], across[1] = right[1], across[2] = right[2];
        else for (float &v : across) v /= across_length;
        const auto vertex = [&](float t, float w, const std::uint8_t *c) {  // t: along from the head (+ ahead), w: across
            GpuDraw::PolyVertex v;
            v.x = p.position[0] + along[0] * t + across[0] * w;
            v.y = p.position[1] + along[1] * t + across[1] * w;
            v.z = p.position[2] + along[2] * t + across[2] * w;
            v.s = v.t = 0.5f;
            v.r = c[0], v.g = c[1], v.b = c[2], v.a = c[3];
            out.push_back(v);
        };
        if (kind() == 2) {
            // (the lead, 2026-12-11: "they look like rain. need to be thicker") Snow is a flake, not a streak: no tail, a
            // square and a diamond over each other (an octagon, twice as dense in the middle), a size in the world
            // (NFS_WEATHER_FLAKE metres across, default 0.06) kept between 1.5 and 6 GS pixels on screen
            static const float flake = env_float("NFS_WEATHER_FLAKE", 0.06f, 0.005f, 1.0f);
            const float pixel = std::max(depth, 0.25f) * tan_half / 320.0f;  // one GS pixel at this depth
            const float h = std::clamp(flake * 0.5f, 0.75f * pixel * size / 1.5f, 3.0f * pixel * size / 1.5f);
            // how far from the middle of the screen (1: its left / right edge): 0.6 as strong in the middle, full
            // from 0.55 out (NFS_WEATHER_CENTRE=<0..1>: the strength in the middle, 1 = no fade)
            static const float centre = env_float("NFS_WEATHER_CENTRE", 0.6f, 0.0f, 1.0f);  // (the lead, later: "the middle ground of what it was and when you changed it": 1 -> 0.25 -> 0.6)
            const float out_by = std::sqrt(side * side + rise * rise) / (std::max(depth, 0.25f) * tan_half);
            const float ft = std::clamp((out_by - 0.08f) / 0.47f, 0.0f, 1.0f);
            const float fade = centre + (1.0f - centre) * ft * ft * (3.0f - 2.0f * ft);
            const std::uint8_t c[4] = {head[0], head[1], head[2], static_cast<std::uint8_t>(static_cast<float>(head[3] * 3 / 4) * fade)};
            const auto corner = [&](float x, float y) {
                GpuDraw::PolyVertex v;
                v.x = p.position[0] + right[0] * x + up[0] * y, v.y = p.position[1] + right[1] * x + up[1] * y, v.z = p.position[2] + right[2] * x + up[2] * y;
                v.s = v.t = 0.5f;
                v.r = c[0], v.g = c[1], v.b = c[2], v.a = c[3];
                out.push_back(v);
            };
            const float q = h * 0.72f;
            corner(-q, -q), corner(-q, q), corner(q, -q), corner(q, q);  // the square
            corner(-h, 0), corner(0, h), corner(0, -h), corner(h, 0);    // the diamond
            // moving: its streak, from where it was NFS_WEATHER_SHUTTER (1.0) frames ago, fading to nothing, facing the
            // camera round its own line; none while it is shorter than a quarter of the flake
            static const float shutter = env_float("NFS_WEATHER_SHUTTER", 1.0f, 0.0f, 4.0f);  // (the lead: "from 30, not 130": a whole frame, no floor but the flake)
            const float trail = std::sqrt(s.against[0] * s.against[0] + s.against[1] * s.against[1] + s.against[2] * s.against[2]) * shutter;
            if (trail > 0.5f * h) {
                const float dir[3] = {s.against[0] * shutter / trail, s.against[1] * shutter / trail, s.against[2] * shutter / trail};
                float side_v[3] = {dir[1] * rel[2] - dir[2] * rel[1], dir[2] * rel[0] - dir[0] * rel[2], dir[0] * rel[1] - dir[1] * rel[0]};
                const float n = std::sqrt(side_v[0] * side_v[0] + side_v[1] * side_v[1] + side_v[2] * side_v[2]);
                if (n > 1e-5f) {
                    const auto end = [&](float back, float w, std::uint8_t alpha) {
                        GpuDraw::PolyVertex v;
                        v.x = p.position[0] - dir[0] * back + side_v[0] / n * w, v.y = p.position[1] - dir[1] * back + side_v[1] / n * w,
                        v.z = p.position[2] - dir[2] * back + side_v[2] / n * w;
                        v.s = v.t = 0.5f;
                        v.r = c[0], v.g = c[1], v.b = c[2], v.a = alpha;
                        out.push_back(v);
                    };
                    end(trail, -q, 0), end(trail, q, 0), end(0.0f, -q, c[3]), end(0.0f, q, c[3]);
                }
            }
            continue;
        }
        vertex(-length - half, -half, tail);
        vertex(-length - half, half, tail);
        vertex(half, -half, head);
        vertex(half, half, head);
    }
    static const bool log = [] { const char *v = std::getenv("NFS_WEATHER_LOG"); return v && *v == '1'; }();
    if (log) {
        static unsigned calls = 0, total_restarts = 0;
        total_restarts += restarts;
        if (++calls % 120 == 0) {
            std::fprintf(stderr, "[weather] view %d: %zu particles, %.1f restarts a call, %.2f frames a step, fov %.1f, eye %.1f %.1f %.1f, forward %.2f %.2f %.2f\n", id,
                         s.particles.size(), total_restarts / 120.0, static_cast<double>(frames), static_cast<double>(fov), static_cast<double>(eye[0]),
                         static_cast<double>(eye[1]), static_cast<double>(eye[2]), static_cast<double>(forward[0]), static_cast<double>(forward[1]),
                         static_cast<double>(forward[2]));
            total_restarts = 0;
        }
    }
}

}  // namespace native::weather
