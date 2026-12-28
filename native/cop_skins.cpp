// The made police skins: see cop_skins.hpp.
#include "cop_skins.hpp"
#include "paths.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <bit>
#include <fstream>
#include <map>
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <vector>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "game/game.hpp"
#include "modern_mode.hpp"
#include "ps2/cpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

namespace native::cop_skins {

namespace {

std::uint32_t name_hash(const std::string &s) {  // (the game's bStringHash)
    std::uint32_t h = 0xFFFFFFFFu;
    for (unsigned char c : s) h = h * 33u + c;
    return h;
}

struct Picture {
    std::uint32_t hash = 0;  // the texture it stands in for
    int w = 0, h = 0;
    std::vector<std::uint8_t> rgba;
};

Picture g_pictures[2];  // the skin and its small "B" picture
bool g_on = false;

void load() {
    const char *v = std::getenv("NFS_COP_SKIN_PREVIEW");
    if (!v || !*v || !game::kRelease) return;
    const std::string spec = v;
    const std::size_t colon = spec.find(':');
    if (colon == std::string::npos) {
        std::fprintf(stderr, "[cop skin] NFS_COP_SKIN_PREVIEW=%s: wanted <CAR>:<paint number>\n", v);
        return;
    }
    const std::string car = spec.substr(0, colon), n = spec.substr(colon + 1);
    const char *dir = std::getenv("NFS_COP_SKIN_DIR");
    const std::string base = std::string(dir && *dir ? dir : native::paths::data("export/cop_skins")) + "/" + car + "_COP_SKIN1";
    const char *ends[2] = {"", "B"};
    for (int i = 0; i < 2; ++i) {
        Picture &p = g_pictures[i];
        const std::string path = base + ends[i] + ".rgba";
        std::ifstream in(path, std::ios::binary);
        char magic[4];
        std::uint32_t size[2];
        if (!in.read(magic, 4) || std::memcmp(magic, "COPS", 4) != 0 || !in.read(reinterpret_cast<char *>(size), sizeof size)) {
            std::fprintf(stderr, "[cop skin] %s: not read (make it with scripts/cop_skin.py %s)\n", path.c_str(), car.c_str());
            continue;
        }
        p.w = static_cast<int>(size[0]), p.h = static_cast<int>(size[1]);
        p.rgba.resize(static_cast<std::size_t>(p.w) * p.h * 4);
        if (!in.read(reinterpret_cast<char *>(p.rgba.data()), static_cast<std::streamsize>(p.rgba.size()))) {
            p.rgba.clear();
            continue;
        }
        p.hash = name_hash(car + "_SKIN" + n + ends[i]);
        g_on = true;
        std::fprintf(stderr, "[cop skin] preview: %s (%d x %d) in place of %s_SKIN%s%s (%08X)\n", path.c_str(), p.w, p.h, car.c_str(), n.c_str(),
                     ends[i], p.hash);
    }
}


// ---- the patches round the words (scripts/cop_skin.py RECIPES: where it puts POLICE and the 9-1-1 mark, one texel wider)
struct Patch {
    float u0, v0, u1, v1;  // on the skin, in texels of its 512 x 320 picture
};
struct CutCar {
    const char *car;
    int w, h;  // the skin's size
    std::vector<Patch> patches;
};
// (the car viewer's livery editor - scripts/livery_editor.py - writes <CAR>_COP_CUTS.txt beside the skin: the boxes of the
// text decals the lead placed, "u0 v0 u1 v1" a line; they take the place of the table's)
const std::vector<CutCar> &cut_cars() {
    static const std::vector<CutCar> t = [] {
        std::vector<CutCar> v = {

    {"DIABLO", 512, 320, {{169, 182, 262, 198}, {455, 120, 489, 145}}},
    // (POLICE and the 911 text of scripts/cop_skin.py's recipes, a texel of margin)
    {"911TURBO", 512, 320, {{202, 146, 298, 164}, {419, 107, 453, 125}}},
    {"VIPERGTS", 512, 320, {{223, 139, 319, 157}, {405, 105, 435, 121}}},
    // (painted by hand in the car viewer: their boxes come with the livery, <CAR>_COP_CUTS.txt)
    {"F50", 512, 320, {}},
    {"SPIDER", 512, 320, {}},
        };
        const char *dir = std::getenv("NFS_COP_SKIN_DIR");
        for (CutCar &k : v) {
            const std::string path = std::string(dir && *dir ? dir : native::paths::data("export/cop_skins")) + "/" + k.car + "_COP_CUTS.txt";
            std::FILE *f = std::fopen(path.c_str(), "r");
            if (!f) continue;
            std::vector<Patch> read;
            char line[256];
            while (std::fgets(line, sizeof line, f)) {
                Patch q{};
                if (line[0] != '#' && std::sscanf(line, "%f %f %f %f", &q.u0, &q.v0, &q.u1, &q.v1) == 4 && q.u1 > q.u0 && q.v1 > q.v0) read.push_back(q);
            }
            std::fclose(f);
            std::fprintf(stderr, "[cop skin] %s: %zu text boxes of the lead's livery (the right side turns them)\n", path.c_str(), read.size());
            k.patches = std::move(read);
        }
        return v;
    }();
    return t;
}

struct Cuts {
    std::vector<std::pair<std::uint32_t, const CutCar *>> solids;  // <CAR>_A .. _D
    std::vector<std::pair<std::uint32_t, const CutCar *>> skins;   // <CAR>_SKIN1 .. 10 and their B pictures
};
const Cuts &cuts_table() {
    static const Cuts t = [] {
        Cuts c;
        for (const CutCar &k : cut_cars()) {
            for (const char *lod : {"_A", "_B", "_C", "_D"}) c.solids.emplace_back(name_hash(std::string(k.car) + lod), &k);
            for (int n = 1; n <= 10; ++n)
                for (const char *end : {"", "B"}) c.skins.emplace_back(name_hash(std::string(k.car) + "_SKIN" + std::to_string(n) + end), &k);
        }
        return c;
    }();
    return t;
}

int pow2(int n) {
    int p = 1;
    while (p < n) p <<= 1;
    return p;
}

Vertex mix(const Vertex &a, const Vertex &b, float t) {
    Vertex o = a;
    const auto f = [t](float x, float y) { return x + (y - x) * t; };
    const auto u8 = [t](std::uint8_t x, std::uint8_t y) { return static_cast<std::uint8_t>(x + (y - x) * t + 0.5f); };
    const auto s8 = [t](std::int8_t x, std::int8_t y) { return static_cast<std::int8_t>(x + (y - x) * t); };
    o.x = f(a.x, b.x), o.y = f(a.y, b.y), o.z = f(a.z, b.z), o.s = f(a.s, b.s), o.t = f(a.t, b.t), o.q = f(a.q, b.q);
    o.r = u8(a.r, b.r), o.g = u8(a.g, b.g), o.b = u8(a.b, b.b), o.a = u8(a.a, b.a);
    o.nx = s8(a.nx, b.nx), o.ny = s8(a.ny, b.ny), o.nz = s8(a.nz, b.nz);
    return o;
}

// the polygon split along one line of the skin (axis 0: s, 1: t): the part with coordinate * sign <= at * sign stays in
// `in`, the rest goes to `out`
void split(const std::vector<Vertex> &poly, int axis, float at, float sign, std::vector<Vertex> &in, std::vector<Vertex> &out) {
    in.clear(), out.clear();
    const auto d = [&](const Vertex &v) { return ((axis ? v.t : v.s) - at) * sign; };
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const Vertex &a = poly[i], &b = poly[(i + 1) % poly.size()];
        const float da = d(a), db = d(b);
        (da <= 0 ? in : out).push_back(a);
        if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
            const Vertex m = mix(a, b, da / (da - db));
            in.push_back(m), out.push_back(m);
        }
    }
}

}

namespace {

// ---- the police cars (new_cars.cpp kNew rows with cop_like)
struct PoliceCar {
    std::int32_t type;
    const char *car;  // its model car: the solids' and skins' names start with it
    std::int32_t like;  // EA's police car it stands beside (new_cars.cpp cop_like): AI police of that type are mixed with it
    std::uint8_t skin;  // its RideInfo.SkinNumber (new_cars.cpp's row: 1, as the game asks of a police car)
    float throttle;     // CopMover.fMaxThrottleAccel (CopMover::ResetMaxThrottleAccel's value for `like`)
    std::int32_t cop_class;  // CopDriver.nCarClass (the CopDriver constructor's value for `like`)
};
constexpr PoliceCar kPoliceCars[] = {
    {131, "DIABLO", 32, 1, 15.0f, 0},
    {132, "911TURBO", 33, 1, 15.0f, 1},  // (CORVETTECOP: 15.0, class 1)
    {133, "VIPERGTS", 33, 1, 15.0f, 1},
    {134, "F50", 32, 1, 15.0f, 0},     // (LAMBOCOP: as the Diablo)
    {135, "SPIDER", 33, 1, 15.0f, 1},
    // (136, the XJ220 on a GT4 body, cut 2026-12-22: cut_cars.inc)
};

bool read_picture(const std::string &path, Picture &p) {
    std::ifstream in(path, std::ios::binary);
    char magic[4];
    std::uint32_t size[2];
    if (!in.read(magic, 4) || std::memcmp(magic, "COPS", 4) != 0 || !in.read(reinterpret_cast<char *>(size), sizeof size)) return false;
    p.w = static_cast<int>(size[0]), p.h = static_cast<int>(size[1]);
    p.rgba.resize(static_cast<std::size_t>(p.w) * p.h * 4);
    if (!in.read(reinterpret_cast<char *>(p.rgba.data()), static_cast<std::streamsize>(p.rgba.size()))) p.rgba.clear();
    return !p.rgba.empty();
}

// ---- a skin laid out again (the lead 2026-12-13: paint drawn on the F50's / the 360 Spider's doors showed on their bumpers
// and ends too - EA's skins are flat paint, one place on the picture for many panels). scripts/gt_cop_atlas.py nfs_layout
// lays the painted shell out as five flat views round the stock skin (kept at its own size in the picture's corner) and
// writes <CAR>_COP_UV.bin. The police type's own body (with_bar's copy; the ordinary car keeps EA's coordinates) takes each
// skin triangle's new place: its own when it is one of the file's (the top detail body's), else by the flat view it faces
// when its stock texels are paint (the lower detail bodies), else the stock skin's copy in the corner (gt_cop_atlas nfs_uv).
struct Relaid {
    int w = 0, h = 0;  // the new skin's size (2048 x 1280)
    float k = 0, lo[3]{}, hi[3]{}, rows[5][2]{};  // texels a metre, the shell's box, each view's corner (left, right, top, front, rear)
    int mw = 0, mh = 0;
    std::vector<std::uint8_t> mask;  // the stock skin's texels: 1 paint
    struct Tri {
        std::uint64_t key[3];
        float at[3][2];
    };
    std::map<std::array<std::uint64_t, 3>, Tri> tris;  // by its three corners (sorted)
};

std::uint64_t corner_key(float x, float y, float z) {
    const auto q = [](float c) { return static_cast<std::uint64_t>(std::llround(static_cast<double>(c) * 1000.0) + (1 << 20)) & 0x1FFFFFu; };
    return q(x) | q(y) << 21 | q(z) << 42;
}

const Relaid *relaid(const char *car) {
    static std::mutex mutex;
    static std::map<std::string, std::unique_ptr<Relaid>> cache;
    std::lock_guard lock(mutex);
    if (const auto it = cache.find(car); it != cache.end()) return it->second.get();
    std::unique_ptr<Relaid> &out = cache[car];
    const char *dir = std::getenv("NFS_COP_SKIN_DIR");
    const std::string path = std::string(dir && *dir ? dir : native::paths::data("export/cop_skins")) + "/" + car + "_COP_UV.bin";
    std::ifstream in(path, std::ios::binary);
    if (!in) return nullptr;
    char magic[4];
    std::uint32_t head[3] = {}, size[2] = {}, count = 0;
    auto r = std::make_unique<Relaid>();
    float f[17];
    if (!in.read(magic, 4) || std::memcmp(magic, "COPU", 4) != 0 || !in.read(reinterpret_cast<char *>(head), sizeof head) || head[0] != 2 ||
        !in.read(reinterpret_cast<char *>(f), sizeof f) || !in.read(reinterpret_cast<char *>(size), sizeof size) || size[0] > 4096 || size[1] > 4096) {
        std::fprintf(stderr, "[cop skin] %s: not a layout file of this version (save the car's livery again in the car viewer)\n", path.c_str());
        return nullptr;
    }
    r->w = static_cast<int>(head[1]), r->h = static_cast<int>(head[2]), r->k = f[0];
    for (int i = 0; i < 3; ++i) r->lo[i] = f[1 + i], r->hi[i] = f[4 + i];
    for (int i = 0; i < 5; ++i) r->rows[i][0] = f[7 + i * 2], r->rows[i][1] = f[8 + i * 2];
    r->mw = static_cast<int>(size[0]), r->mh = static_cast<int>(size[1]);
    r->mask.resize(static_cast<std::size_t>(r->mw) * r->mh);
    if (!in.read(reinterpret_cast<char *>(r->mask.data()), static_cast<std::streamsize>(r->mask.size())) || !in.read(reinterpret_cast<char *>(&count), 4) ||
        count > 200000 || r->w < 1 || r->h < 1)
        return nullptr;
    for (std::uint32_t i = 0; i < count; ++i) {
        float t[15];
        if (!in.read(reinterpret_cast<char *>(t), sizeof t)) break;
        Relaid::Tri tri{};
        int order[3] = {0, 1, 2};
        std::uint64_t keys[3];
        for (int c = 0; c < 3; ++c) keys[c] = corner_key(t[c * 3], t[c * 3 + 1], t[c * 3 + 2]);
        std::sort(order, order + 3, [&](int a, int b) { return keys[a] < keys[b]; });
        for (int c = 0; c < 3; ++c) tri.key[c] = keys[order[c]], tri.at[c][0] = t[9 + order[c] * 2], tri.at[c][1] = t[10 + order[c] * 2];
        r->tris.emplace(std::array<std::uint64_t, 3>{tri.key[0], tri.key[1], tri.key[2]}, tri);
    }
    std::fprintf(stderr, "[cop skin] %s: the skin laid out again (%d x %d, %zu triangles with a place of their own)\n", path.c_str(), r->w, r->h, r->tris.size());
    out = std::move(r);
    return out.get();
}

// the police type's body on the new layout (each skin strip's triangles apart: a corner two triangles share has two places)
void relay(SolidMesh &mesh, const CutCar &car, const Relaid &r) {
    const float pw = static_cast<float>(pow2(car.w)), ph = static_cast<float>(pow2(car.h));
    const float fs = static_cast<float>(car.w) / (static_cast<float>(r.w) * pw), ft = static_cast<float>(car.h) / (static_cast<float>(r.h) * ph);
    const float midx = (r.lo[0] + r.hi[0]) * 0.5f;
    std::size_t own = 0, by_view = 0, corner = 0;
    for (StripMesh &strip : mesh.strips) {
        bool skin = false;
        for (const auto &[hash, c] : cuts_table().skins) skin = skin || (hash == strip.texture_hash && c == &car);
        const std::size_t count = strip.indices.size() / 3;
        if (!skin || !count || count * 3 > 65535) continue;
        std::vector<Vertex> verts;
        std::vector<std::uint16_t> indices;
        verts.reserve(count * 3), indices.reserve(count * 3);
        for (std::size_t i = 0; i < count; ++i) {
            Vertex v[3] = {strip.vertices[strip.indices[i * 3]], strip.vertices[strip.indices[i * 3 + 1]], strip.vertices[strip.indices[i * 3 + 2]]};
            std::uint64_t keys[3];
            for (int c = 0; c < 3; ++c) keys[c] = corner_key(v[c].x, v[c].y, v[c].z);
            std::array<std::uint64_t, 3> sorted{keys[0], keys[1], keys[2]};
            std::sort(sorted.begin(), sorted.end());
            float at[3][2];
            const float cu = (v[0].s + v[1].s + v[2].s) / 3.0f * pw, cv = (v[0].t + v[1].t + v[2].t) / 3.0f * ph;
            if (const auto it = r.tris.find(sorted); it != r.tris.end()) {
                for (int c = 0; c < 3; ++c)
                    for (int k = 0; k < 3; ++k)
                        if (it->second.key[k] == keys[c]) {
                            at[c][0] = it->second.at[k][0], at[c][1] = it->second.at[k][1];
                            break;
                        }
                ++own;
            } else if (cu >= 0 && cv >= 0 && cu < static_cast<float>(r.mw) && cv < static_cast<float>(r.mh) &&
                       r.mask[static_cast<std::size_t>(cv) * r.mw + static_cast<std::size_t>(cu)]) {
                // (the flat view it faces: gt_cop_atlas.py nfs_view / place)
                const float ax = v[0].x, ay = v[0].y, az = v[0].z, bx = v[1].x, by = v[1].y, bz = v[1].z, cx = v[2].x, cy = v[2].y, cz = v[2].z;
                const float n0 = std::fabs((by - ay) * (cz - az) - (bz - az) * (cy - ay)), n1 = std::fabs((bz - az) * (cx - ax) - (bx - ax) * (cz - az)),
                            n2 = std::fabs((bx - ax) * (cy - ay) - (by - ay) * (cx - ax));
                const int view = n2 >= 0.9f * std::max(n0, n1) ? 2 : n1 >= n0 ? (ay + by + cy > 0 ? 0 : 1) : (ax + bx + cx) / 3.0f > midx ? 3 : 4;
                for (int c = 0; c < 3; ++c) {
                    const float x = v[c].x, y = v[c].y, z = v[c].z;
                    at[c][0] = r.rows[view][0] + (view == 0 || view == 2 ? r.hi[0] - x : view == 1 ? x - r.lo[0] : view == 3 ? y - r.lo[1] : r.hi[1] - y) * r.k;
                    at[c][1] = r.rows[view][1] + (view == 2 ? y - r.lo[1] : r.hi[2] - z) * r.k;
                }
                ++by_view;
            } else {
                for (int c = 0; c < 3; ++c) at[c][0] = v[c].s * pw, at[c][1] = v[c].t * ph;
                ++corner;
            }
            for (int c = 0; c < 3; ++c) {
                v[c].s = at[c][0] * fs, v[c].t = at[c][1] * ft;
                indices.push_back(static_cast<std::uint16_t>(verts.size()));
                verts.push_back(v[c]);
            }
        }
        strip.vertices = std::move(verts), strip.indices = std::move(indices);
    }
    if (static int told = 0; told++ < 12)
        std::fprintf(stderr, "[cop skin] %s body %08X on the new layout: %zu skin triangles at a place of their own, %zu by the view they face, %zu in the stock skin's corner\n",
                     car.car, mesh.name_hash, own, by_view, corner);
}

}

const char *police_car(std::int32_t type) {
    if (type < 64) return nullptr;
    for (const PoliceCar &pc : kPoliceCars)
        if (pc.type == type) return pc.car;
    return nullptr;
}

std::string gt_body_file(std::int32_t type) {
    const char *car = police_car(type);
    if (!car) return {};
    // (asked every frame by gt3_body's flares: the file looked for once)
    static std::mutex mutex;
    static std::map<std::int32_t, std::string> found;
    std::lock_guard lock(mutex);
    if (const auto it = found.find(type); it != found.end()) return it->second;
    const char *dir = std::getenv("NFS_COP_SKIN_DIR");
    const std::string path = std::string(dir && *dir ? dir : native::paths::data("export/cop_skins")) + "/" + car + "_COP_BODY3.gt3m";
    return found[type] = std::ifstream(path) ? path : std::string();
}

bool police_part(const char *solid_name) {
    for (const PoliceCar &pc : kPoliceCars)
        if (std::strncmp(solid_name, pc.car, std::strlen(pc.car)) == 0) return true;
    return false;
}

std::shared_ptr<const DecodedTexture> made(std::int32_t type, const DecodedTexture &game_image) {
    const char *car = police_car(type);
    if (!car || game_image.rgba.empty()) return nullptr;
    int small = -1;  // 0: the skin, 1: its small B picture
    for (int n = 1; n <= 10 && small < 0; ++n)
        for (int b = 0; b < 2; ++b)
            if (name_hash(std::string(car) + "_SKIN" + std::to_string(n) + (b ? "B" : "")) == game_image.name_hash) small = b;
    if (small < 0) return nullptr;
    static std::mutex mutex;
    static std::unordered_map<std::uint32_t, std::shared_ptr<const DecodedTexture>> cache;  // by the game picture's name
    std::lock_guard lock(mutex);
    static std::unordered_map<std::uint32_t, std::size_t> cache_for;  // (the game picture's size it was made for)
    if (auto it = cache.find(game_image.name_hash); it != cache.end() && cache_for[game_image.name_hash] == game_image.rgba.size()) return it->second;
    cache_for[game_image.name_hash] = game_image.rgba.size();
    Picture p;
    const char *dir = std::getenv("NFS_COP_SKIN_DIR");
    const std::string path = std::string(dir && *dir ? dir : native::paths::data("export/cop_skins")) + "/" + car + "_COP_SKIN1" + (small ? "B" : "") + ".rgba";
    std::shared_ptr<DecodedTexture> out;
    // (the picture may be a whole number of times the game's size: scripts/cop_skin.py BIG, smooth edges)
    const int scale = game_image.width > 0 && game_image.height > 0 && read_picture(path, p) ? std::max((p.w + game_image.width - 1) / game_image.width, (p.h + game_image.height - 1) / game_image.height) : 0;
    if (scale < 1 || scale > 8) {
        std::fprintf(stderr, "[cop skin] %s: not read or not the skin's size (make it with scripts/cop_skin.py %s): car %d keeps its paint\n", path.c_str(), car, type);
    } else {
        // (the padding round the picture and every alpha - the gloss map - stay the game's, each texel `scale` square)
        out = std::make_shared<DecodedTexture>();
        out->name_hash = game_image.name_hash, out->width = game_image.width * scale, out->height = game_image.height * scale;
        out->rgba.resize(static_cast<std::size_t>(out->width) * out->height * 4);
        for (int y = 0; y < out->height; ++y) {
            const std::uint8_t *game = &game_image.rgba[static_cast<std::size_t>(y / scale) * game_image.width * 4];
            std::uint8_t *to = &out->rgba[static_cast<std::size_t>(y) * out->width * 4];
            for (int x = 0; x < out->width; ++x) {
                std::memcpy(to + x * 4, game + (x / scale) * 4, 4);
                if (x < p.w && y < p.h) std::memcpy(to + x * 4, &p.rgba[(static_cast<std::size_t>(y) * p.w + x) * 4], 3);
            }
        }
        if (const Relaid *r = relaid(car)) {
            // a skin laid out again: the gloss map with it - the game's own under the stock skin's copy in the corner, the
            // paint's (the commonest alpha of the stock skin's paint texels) on the rest
            const CutCar *cc = nullptr;
            for (const CutCar &k : cut_cars())
                if (std::strcmp(k.car, car) == 0) cc = &k;
            if (cc && r->mw > 0) {
                const int gw = game_image.width, gh = game_image.height;
                std::size_t hist[256] = {};
                for (int my = 0; my < r->mh; ++my)
                    for (int mx = 0; mx < r->mw; ++mx)
                        if (const int gx = mx * gw / cc->w, gy = my * gw / cc->w; r->mask[static_cast<std::size_t>(my) * r->mw + mx] && gx < gw && gy < gh)
                            ++hist[game_image.rgba[(static_cast<std::size_t>(gy) * gw + gx) * 4 + 3]];
                const std::uint8_t paint = static_cast<std::uint8_t>(std::max_element(hist, hist + 256) - hist);
                const int cw = p.w * cc->w / r->w, ch = p.h * cc->h / r->h;  // the stock skin's copy
                for (int y = 0; y < p.h && y < out->height; ++y)
                    for (int x = 0; x < p.w && x < out->width; ++x) {
                        std::uint8_t &a = out->rgba[(static_cast<std::size_t>(y) * out->width + x) * 4 + 3];
                        if (x < cw && y < ch && cw > 0)
                            a = game_image.rgba[(static_cast<std::size_t>(std::min(gh - 1, y * gw / cw)) * gw + std::min(gw - 1, x * gw / cw)) * 4 + 3];
                        else
                            a = paint;
                    }
            }
        }
        std::fprintf(stderr, "[cop skin] car %d (%s): %s (%d x %d) on its skin %08X\n", type, car, path.c_str(), p.w, p.h, game_image.name_hash);
    }
    return cache[game_image.name_hash] = out;
}

// ---- the roof bar
namespace {

struct BarFile {
    bool read = false;
    std::shared_ptr<const DecodedTexture> pictures[2];
    std::vector<StripMesh> strips;
    std::vector<int> picture;  // each strip's
    std::vector<std::uint32_t> flags, light;  // each strip's eStripEntry.Flags and light material (name hash, 0: the default)
    struct Marker {
        std::uint32_t name;
        float x, y, z;
        std::uint32_t param;
    };
    std::vector<Marker> markers;
};

const BarFile &bar_file(const char *car) {
    static std::mutex mutex;
    static std::map<std::string, BarFile> files;
    std::lock_guard lock(mutex);
    BarFile &b = files[car];
    if (b.read) return b;
    b.read = true;
    const char *dir = std::getenv("NFS_COP_SKIN_DIR");
    const std::string path = std::string(dir && *dir ? dir : native::paths::data("export/cop_skins")) + "/" + car + "_COP_BAR.bin";
    std::ifstream in(path, std::ios::binary);
    const auto u32 = [&] { std::uint32_t v = 0; in.read(reinterpret_cast<char *>(&v), 4); return v; };
    char magic[4] = {};
    in.read(magic, 4);
    const std::uint32_t version = u32(), npic = u32(), nstrips = u32(), nmarkers = u32();
    if (!in || std::memcmp(magic, "COPB", 4) != 0 || version != 2 || npic != 2 || nstrips > 256 || nmarkers > 64) {
        std::fprintf(stderr, "[cop skin] %s: not read (make it with scripts/cop_skin.py %s): no roof bar\n", path.c_str(), car);
        return b;
    }
    for (std::uint32_t k = 0; k < npic; ++k) {
        auto t = std::make_shared<DecodedTexture>();
        t->width = static_cast<int>(u32()), t->height = static_cast<int>(u32());
        if (!in || t->width <= 0 || t->height <= 0 || t->width > 2048 || t->height > 2048) return b;
        t->name_hash = name_hash(std::string(car) + "_COP_BAR" + std::to_string(k));
        t->rgba.resize(static_cast<std::size_t>(t->width) * t->height * 4);
        in.read(reinterpret_cast<char *>(t->rgba.data()), static_cast<std::streamsize>(t->rgba.size()));
        b.pictures[k] = t;
    }
    for (std::uint32_t k = 0; k < nstrips && in; ++k) {
        const std::uint32_t pic = u32(), flags = u32(), light = u32(), nv = u32(), ni = u32();
        if (!in || pic > 1 || nv > 65535 || ni > 200000) break;
        StripMesh sm;
        sm.vertices.resize(nv);
        for (Vertex &v : sm.vertices) {
            float f[5];
            std::uint8_t c[8];
            in.read(reinterpret_cast<char *>(f), sizeof f), in.read(reinterpret_cast<char *>(c), sizeof c);
            v.x = f[0], v.y = f[1], v.z = f[2], v.s = f[3], v.t = f[4];
            v.r = c[0], v.g = c[1], v.b = c[2], v.a = c[3];
            v.nx = static_cast<std::int8_t>(c[4]), v.ny = static_cast<std::int8_t>(c[5]), v.nz = static_cast<std::int8_t>(c[6]);
        }
        sm.indices.resize(ni);
        in.read(reinterpret_cast<char *>(sm.indices.data()), static_cast<std::streamsize>(ni * 2));
        if (!in) break;
        b.strips.push_back(std::move(sm)), b.picture.push_back(static_cast<int>(pic)), b.flags.push_back(flags), b.light.push_back(light);
    }
    for (std::uint32_t k = 0; k < nmarkers && in; ++k) {
        BarFile::Marker m{};
        in.read(reinterpret_cast<char *>(&m), sizeof m);
        if (in) b.markers.push_back(m);
    }
    std::fprintf(stderr, "[cop skin] %s: the roof bar, %zu strips, %zu light markers\n", path.c_str(), b.strips.size(), b.markers.size());
    return b;
}

}

std::shared_ptr<const DecodedTexture> bar_picture(std::int32_t type, int k) {
    const char *car = police_car(type);
    return car && k >= 0 && k < 2 ? bar_file(car).pictures[k] : nullptr;
}

RoofBar with_bar(const std::shared_ptr<const SolidMesh> &body, std::int32_t type) {
    RoofBar out;
    const char *car = police_car(type);
    if (!car || !body) return out;
    const BarFile &b = bar_file(car);
    if (b.strips.empty() || !b.pictures[0] || !b.pictures[1]) return out;
    struct Made {
        std::weak_ptr<const SolidMesh> body;
        std::shared_ptr<const SolidMesh> mesh;
    };
    static std::mutex mutex;
    static std::map<const SolidMesh *, Made> made;  // by the body mesh (a new one when the body is decoded again: damage)
    std::lock_guard lock(mutex);
    for (auto it = made.begin(); it != made.end();) it = it->second.body.expired() ? made.erase(it) : std::next(it);
    Made &m = made[body.get()];
    if (!m.mesh) {
        auto mesh = std::make_shared<SolidMesh>(*body);
        mesh->gpu = nullptr;
        // (a skin laid out again: this police type's body takes the new coordinates)
        if (const Relaid *r = relaid(car))
            for (const CutCar &k : cut_cars())
                if (std::strcmp(k.car, car) == 0) relay(*mesh, k, *r);
        // (entry: the strip's place in the job's strips - the draw takes its texture and shading by it)
        for (const StripMesh &sm : b.strips) {
            mesh->strips.push_back(sm), mesh->triangles += sm.indices.size() / 3;
            mesh->strips.back().entry = static_cast<int>(mesh->strips.size() - 1);
        }
        set_bounds(*mesh);
        m.body = body, m.mesh = mesh;
    }
    out.mesh = m.mesh, out.first = body->strips.size(), out.picture = b.picture, out.flags = b.flags, out.light = b.light;
    return out;
}

bool gt_marker(std::int32_t type, int index, float *out) {
    if (gt_body_file(type).empty()) return false;
    const BarFile &b = bar_file(police_car(type));
    if (index < 0 || static_cast<std::size_t>(index) >= b.markers.size()) return false;
    if (out) out[0] = b.markers[static_cast<std::size_t>(index)].x, out[1] = b.markers[static_cast<std::size_t>(index)].y, out[2] = b.markers[static_cast<std::size_t>(index)].z;
    return true;
}

// ---- AI police (the lead 2026-12-12: "Mixed: in races that get Murcielago cops, each cop is a Diablo or a Murcielago at
// random"). FrontendDatabase::SetupCarsForRace picks one EA police type (CarTypeInfoArray 0..63, UsageType COP, the nearest
// CarClass) for every cop of the race; after it, each DRIVER_TYPE_COP driver in that type's car gets our police car or keeps
// EA's by a coin from the frame count and its place in the table (the same in a replay). NFS_COP_MIX=0: none, =all: every one.
bool mixes() {
    static const int mode = [] {
        const char *e = std::getenv("NFS_COP_MIX");
        return e && *e == '0' ? 0 : e && std::strcmp(e, "all") == 0 ? 2 : 1;
    }();
    return mode != 0 && native::modern_mode::on();
}

void mix_ai_cops() {
    // (2026-12-27, tests: GitHub issue 2 "the police 911 Turbo does not move") NFS_COP_FORCE=<car type of kPoliceCars>: every AI cop
    // of the race is that police car, whatever EA's type was. Unset: nothing
    static const std::int32_t force = [] { const char *e = std::getenv("NFS_COP_FORCE"); return e && *e ? std::atoi(e) : -1; }();
    if (force >= 0 && native::modern_mode::on()) {
        const PoliceCar *pc = nullptr;
        static PoliceCar ea{0, "EA", 0, 1, 0.0f, 0};  // (EA's own police types, 32 LAMBOCOP / 33 CORVETTECOP ...: skin 1)
        if (force < 64) ea.type = force, pc = &ea;
        for (const PoliceCar &p : kPoliceCars) if (p.type == force) pc = &p;
        const std::uint32_t table = ps2::ld32(game::TheRaceParameters + 0x304u);
        const std::int32_t count = static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters + 0x308u));
        for (std::int32_t i = 0; pc && table && i < count && i < 64; ++i) {
            const std::uint32_t d = table + static_cast<std::uint32_t>(i) * 0x18u;
            if (ps2::ld32(d + 8u) != 4u) continue;
            std::fprintf(stderr, "[cop skin] NFS_COP_FORCE: AI cop %d drives car %d (%s police) in place of car %d\n", i, pc->type, pc->car,
                         static_cast<int>(ps2::ld32(d + 0xCu)));
            ps2::st32(d + 0xCu, static_cast<std::uint32_t>(pc->type));
            ps2::st8(d + 0x11u, pc->skin);
        }
        return;
    }
    if (!mixes()) return;
    static const bool all = [] { const char *e = std::getenv("NFS_COP_MIX"); return e && std::strcmp(e, "all") == 0; }();
    const std::uint32_t table = ps2::ld32(game::TheRaceParameters + 0x304u);  // pDriverInfoTable, NumDriverInfo
    const std::int32_t count = static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters + 0x308u));
    if (!table || count <= 0 || count > 64) return;
    for (std::int32_t i = 0; i < count; ++i) {
        const std::uint32_t d = table + static_cast<std::uint32_t>(i) * 0x18u;  // DriverInfo: +8 DriverType, +0xC CurrentRideInfo (Type, InstanceIndex, SkinNumber ..)
        if (ps2::ld32(d + 8u) != 4u) continue;  // DRIVER_TYPE_COP
        if (static const bool log = std::getenv("NFS_COP_MIX_LOG") != nullptr; log)
            std::fprintf(stderr, "[cop skin] AI cop %d of the race: car type %d, skin %d\n", i, static_cast<int>(ps2::ld32(d + 0xCu)), static_cast<int>(ps2::ld8(d + 0x11u)));
        // EA's car and each of ours beside it with the same chance (one of ours: a coin; the Corvette cop's two: one in three)
        const std::int32_t ea = static_cast<std::int32_t>(ps2::ld32(d + 0xCu));
        std::uint64_t ours = 0;
        for (const PoliceCar &pc : kPoliceCars) ours += pc.like == ea;
        if (!ours) continue;
        std::uint64_t h = (ps2::frame_count() + 1) * 0x9E3779B97F4A7C15ull + static_cast<std::uint64_t>(i) * 0xC2B2AE3D27D4EB4Full;
        h ^= h >> 29, h *= 0xBF58476D1CE4E5B9ull, h ^= h >> 32;
        std::uint64_t pick = all ? h % ours : h % (ours + 1);  // (`ours`: EA's stays)
        if (pick == ours) continue;
        for (const PoliceCar &pc : kPoliceCars) {
            if (pc.like != ea || pick--) continue;
            ps2::st32(d + 0xCu, static_cast<std::uint32_t>(pc.type));
            ps2::st8(d + 0x11u, pc.skin);
            std::fprintf(stderr, "[cop skin] AI cop %d of the race drives car %d (%s police) in place of car %d\n", i, pc.type, pc.car, pc.like);
            break;
        }
    }
}

namespace {
// CopMover::ResetMaxThrottleAccel(CopMover *) (CopDriver's think calls it every tick, the CopMover constructor once): a
// switch on the car's type that gives our police car nothing - its value as EA's car of `like`. And the CopDriver
// constructor's switch (nCarClass, not set for our type): set here once the car has this mover and a driver (an AI cop's
// is a CopDriver; a player's police car has no CopMover).
bool reset_max_throttle_accel(ps2::Cpu &c) {
    const std::uint32_t mover = c.r[4].w[0];
    const std::uint32_t car = mover ? ps2::ld32(mover + 8u) : 0u;  // CopMover.pCar
    const std::uint32_t info = car ? ps2::ld32(car + 0xCu) : 0u;   // Car.pCarTypeInfo
    if (!info) return false;
    const std::int32_t type = static_cast<std::int32_t>(ps2::ld32(info + 0x534u));
    if (type < 64) return false;
    for (const PoliceCar &pc : kPoliceCars)
        if (pc.type == type) {
            ps2::st32(mover + 0x3Cu, std::bit_cast<std::uint32_t>(pc.throttle));  // fMaxThrottleAccel
            if (const std::uint32_t driver = ps2::ld32(car + 0x28u); driver && ps2::ld32(car + 0x30u) == mover)  // Car.pCarController (the CopDriver; +0x2C pCarDriver is its inner NullDriver: H165), pCarMover
                if (static_cast<std::int32_t>(ps2::ld32(driver + 0x48u)) != pc.cop_class) ps2::st32(driver + 0x48u, static_cast<std::uint32_t>(pc.cop_class));
            return true;
        }
    return false;
}
}

void lights(std::uint32_t ri, std::int32_t type) {
    const char *car = police_car(type);
    if (!ri || !car) return;
    // (testing) NFS_COP_LIGHTS_ON=1: the game's own ForceCopLightsOn, so the roof lights flash without a chase
    if (static const bool force = [] { const char *e = std::getenv("NFS_COP_LIGHTS_ON"); return e && *e == '1'; }(); force) ps2::st32(game::ForceCopLightsOn, 1);
    constexpr std::uint32_t kRed = 0x1E4150B4u, kBlue = 0xE662C161u, kWhite = 0xB4348DBAu;
    const std::uint32_t list = ri + 0x368u;  // CarRenderInfo.LightFlareList (a bTList: HeadNode Next / Prev)
    std::uint32_t node = ps2::ld32(list);
    for (int guard = 0; node && node != list && guard < 96; ++guard, node = ps2::ld32(node)) {
        const std::uint32_t name = ps2::ld32(node + 8u);
        if (name == kRed || name == kBlue || name == kWhite) return;  // it has them
    }
    if (!node) return;  // (the list is not made yet)
    const BarFile &b = bar_file(car);
    const std::uint32_t pool = ps2::ld32(game::eLightFlareSlotPool);
    int added = 0;
    for (const BarFile::Marker &m : b.markers) {
        if (!pool) break;
        std::uint32_t fl;
        {
            ps2::Cpu &cpu = ps2::g_cpu;
            const ps2::Cpu saved = cpu;
            {
                ps2::NoUnwind hold;
                cpu.r[4].sd[0] = static_cast<std::int32_t>(pool);
                ps2::call(cpu, game::bOMalloc, 32);
                fl = cpu.r[2].w[0];
            }
            cpu = saved;
        }
        if (!fl) break;
        // as CarRenderInfo::CreateCarLightFlares fills one from a marker: NameHash, Enabled 1, Type (4 red, 5 blue, 6 white),
        // Flags (1 red / blue), Name "", Position = the marker - PivotPosition (+0x30), Direction = CarLightFlareNormals[Param byte 1]
        for (std::uint32_t q = 8; q < 0x50u; q += 4) ps2::st32(fl + q, 0);
        ps2::st32(fl + 8u, m.name);
        ps2::st8(fl + 0xCu, 1), ps2::st8(fl + 0xDu, m.name == kRed ? 4 : m.name == kBlue ? 5 : 6);
        ps2::st16(fl + 0xEu, m.name == kWhite ? 0 : 1);
        const float pos[3] = {m.x, m.y, m.z};
        const std::uint32_t normal = game::CarLightFlareNormals + ((m.param >> 8) & 0xFFu) % 6u * 16u;
        for (std::uint32_t k = 0; k < 3; ++k) {
            ps2::st32(fl + 0x30u + 4u * k, std::bit_cast<std::uint32_t>(pos[k] - std::bit_cast<float>(ps2::ld32(ri + 0x30u + 4u * k))));
            ps2::st32(fl + 0x40u + 4u * k, ps2::ld32(normal + 4u * k));
        }
        const std::uint32_t prev = ps2::ld32(list + 4u);
        ps2::st32(prev, fl), ps2::st32(list + 4u, fl), ps2::st32(fl, list), ps2::st32(fl + 4u, prev);
        ++added;
    }
    if (static int told = 0; told++ < 12)
        std::fprintf(stderr, "[cop skin] car %d (%s): %d cop light flares added to its CarRenderInfo %08X\n", type, car, added, ri);
}

bool cuts(std::uint32_t solid_name_hash) {
    for (const auto &[hash, car] : cuts_table().solids)
        if (hash == solid_name_hash) return true;
    return false;
}

void cut(SolidMesh &mesh) {
    const CutCar *car = nullptr;
    for (const auto &[hash, c] : cuts_table().solids)
        if (hash == mesh.name_hash) car = c;
    if (!car) return;
    // the mesh's s / t are in the texture as the GS holds it (512 x 320 in 512 x 512: t runs to 320 / 512)
    const float su = 1.0f / static_cast<float>(pow2(car->w)), sv = 1.0f / static_cast<float>(pow2(car->h));
    std::size_t made = 0, turned = 0;
    for (StripMesh &strip : mesh.strips) {
        bool skin = false;
        for (const auto &[hash, c] : cuts_table().skins) skin = skin || (hash == strip.texture_hash && c == car);
        if (!skin) continue;
        std::vector<std::uint16_t> keep;
        std::vector<Vertex> poly, in, out, rest;
        const std::size_t count = strip.indices.size() / 3;
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint16_t ia = strip.indices[i * 3], ib = strip.indices[i * 3 + 1], ic = strip.indices[i * 3 + 2];
            const Vertex va = strip.vertices[ia], vb = strip.vertices[ib], vc = strip.vertices[ic];
            const Patch *hit = nullptr;
            if (va.y < 0 && vb.y < 0 && vc.y < 0)  // (the right side: the left reads right as it is)
                for (const Patch &p : car->patches) {
                    const float u0 = p.u0 * su, u1 = p.u1 * su, v0 = p.v0 * sv, v1 = p.v1 * sv;
                    if (std::max({va.s, vb.s, vc.s}) > u0 && std::min({va.s, vb.s, vc.s}) < u1 && std::max({va.t, vb.t, vc.t}) > v0 &&
                        std::min({va.t, vb.t, vc.t}) < v1)
                        hit = &p;
                }
            if (!hit || strip.vertices.size() > 60000) {
                keep.insert(keep.end(), {ia, ib, ic});
                continue;
            }
            const float u0 = hit->u0 * su, u1 = hit->u1 * su, v0 = hit->v0 * sv, v1 = hit->v1 * sv;
            const auto emit = [&](const std::vector<Vertex> &p, bool turn) {
                if (p.size() < 3) return;
                const std::uint16_t base = static_cast<std::uint16_t>(strip.vertices.size());
                for (Vertex v : p) {
                    if (turn) v.s = u0 + u1 - v.s;
                    strip.vertices.push_back(v);
                }
                for (std::size_t k = 1; k + 1 < p.size(); ++k)
                    keep.insert(keep.end(), {base, static_cast<std::uint16_t>(base + k), static_cast<std::uint16_t>(base + k + 1)});
                ++made, turned += turn;
            };
            poly = {va, vb, vc};
            // what lies past each side of the rectangle is kept as it is; what is left inside all four is turned
            split(poly, 0, u0, -1.0f, in, out), emit(out, false), poly = in;
            split(poly, 0, u1, 1.0f, in, out), emit(out, false), poly = in;
            split(poly, 1, v0, -1.0f, in, out), emit(out, false), poly = in;
            split(poly, 1, v1, 1.0f, in, out), emit(out, false), poly = in;
            emit(poly, true);
        }
        strip.indices = std::move(keep);
        if (strip.indices.size() % 3) strip.indices.resize(strip.indices.size() / 3 * 3);
    }
    mesh.triangles = 0;
    for (const StripMesh &strip : mesh.strips) mesh.triangles += strip.indices.size() / 3;
    static const bool log = [] { const char *v = std::getenv("NFS_COP_SKIN_LOG"); return v && *v && *v != '0'; }();
    if (log) std::fprintf(stderr, "[cop skin] %s body %08X: %zu pieces made on the right side, %zu of them turned\n", car->car, mesh.name_hash, made, turned);
}

const std::uint8_t *preview(const DecodedTexture &image, std::vector<std::uint8_t> &scratch) {
    static std::once_flag once;
    std::call_once(once, load);
    if (!g_on || !modern_mode::on() || image.rgba.empty()) return nullptr;
    for (const Picture &p : g_pictures) {
        if (p.rgba.empty() || p.hash != image.name_hash || p.w > image.width || p.h > image.height) continue;
        scratch = image.rgba;  // (the padding round the picture and every alpha stay the game's)
        for (int y = 0; y < p.h; ++y) {
            const std::uint8_t *from = &p.rgba[static_cast<std::size_t>(y) * p.w * 4];
            std::uint8_t *to = &scratch[static_cast<std::size_t>(y) * image.width * 4];
            for (int x = 0; x < p.w; ++x) std::memcpy(to + x * 4, from + x * 4, 3);
        }
        return scratch.data();
    }
    return nullptr;
}

}

NFS_NATIVE(game::CopMover_ResetMaxThrottleAccel_hook, "CopMover::ResetMaxThrottleAccel", native::cop_skins::reset_max_throttle_accel);
