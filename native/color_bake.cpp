// (H157) the colour bake's packs read and laid over the models' prelit colours: color_bake.hpp, the file: scripts/bake/pack.py
#include "color_bake.hpp"
#include "paths.hpp"
#include "colour_smooth.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "ps2/memory.hpp"
#include "game/game.hpp"
#include "ground_sun.hpp"
#include "guest_types.hpp"
#include "modern_mode.hpp"
#include "test_maps.hpp"
#include "solid_geometry.hpp"

namespace native::color_bake {
namespace {

std::atomic<std::uint32_t> g_generation{0};  // (odd: EA's colours shown)

struct Strip { std::uint32_t entry, kind; std::vector<float> tint; };
using Kinds = std::vector<std::string>;  // the materials' names (material_map.py)
struct Book { Kinds kinds; std::unordered_map<std::uint32_t, std::vector<Strip>> models; };
using Pack = Book;

std::shared_ptr<const Pack> read_pack(const std::string &path, std::uint32_t route) {
    auto pack = std::make_shared<Pack>();
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return pack;
    const auto u32 = [&](std::uint32_t &v) { return std::fread(&v, 4, 1, f) == 1; };
    char magic[8];
    std::uint32_t number = 0, models = 0, kinds = 0;
    bool ok = std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, "NFSBAKE2", 8) == 0 && u32(number) && u32(models) && u32(kinds) && number == route && models < 100000 && kinds <= 64;
    for (std::uint32_t k = 0; ok && k < kinds; ++k) {
        char name[17] = {};
        ok = std::fread(name, 1, 16, f) == 16;
        pack->kinds.emplace_back(name);
    }
    for (std::uint32_t m = 0; ok && m < models; ++m) {
        std::uint32_t hash = 0, strips = 0;
        ok = u32(hash) && u32(strips) && strips <= 4096;
        std::vector<Strip> list;
        for (std::uint32_t k = 0; ok && k < strips; ++k) {
            Strip s{};
            std::uint32_t points = 0;
            ok = u32(s.entry) && u32(points) && u32(s.kind) && points <= 256 && s.kind < kinds;
            if (!ok) break;
            s.tint.resize(points * 3u);
            ok = std::fread(s.tint.data(), 4, s.tint.size(), f) == s.tint.size();
            list.push_back(std::move(s));
        }
        if (ok) pack->models[hash] = std::move(list);
    }
    std::fclose(f);
    if (!ok) pack->models.clear();
    std::fprintf(stderr, "[bake] %s: %s, %zu models\n", path.c_str(), ok ? "read" : "NOT READ (another route's, an older kind or damaged)", pack->models.size());
    return pack;
}

// the pack in use (tick: the track being driven and its settings' look); null: EA's colours
std::mutex g_pack_mutex;
std::shared_ptr<const Pack> g_pack;
std::shared_ptr<const Pack> current() {
    std::lock_guard lock(g_pack_mutex);
    return g_pack;
}

}  // namespace

bool has(std::uint32_t name_hash) {
    const auto pack = current();
    return (pack && pack->models.count(name_hash) != 0) || ground_sun::ground(name_hash, ~0u);
}

void toggle() {
    ground_sun::show((g_generation.load(std::memory_order_relaxed) & 1u) != 0);  // (the baked shadows with the colours)
    g_generation.fetch_add(1, std::memory_order_relaxed);
}
std::uint32_t generation() { return g_generation.load(std::memory_order_relaxed); }

// (the lead, 2026-12-16: "limiting colors, less reds more blue", "a graph of each 10 point color correction") the corrections, no new bake: the
// tint's strength, how far a colour may move, each material's share, and a gain for red, green and blue at ten steps of the light's brightness
struct Grade {
    std::string look;  // (the lighting's folder; ea or none: EA's colours)
    float shadows = 1.0f;                  // (the baked shadows' strength, ground_sun.hpp; 0: EA's)
    std::vector<ground_sun::Place> eas;    // (ea_shadow <x> <y> <metres>: there EA's stay)
    bool smooth = true;  // (EA's 5-bit steps smoothed first, colour_smooth.hpp; smooth 0: as EA rounded them)
    float strength = 2.0f, limit = 0.0f, blue = 0.0f;  // (limit, blue: in logarithms, 0: none; blue: how far blue may rise over red)
    std::array<std::array<float, 10>, 3> gain{};  // (fractions: 0 as baked, -0.5 half, 0.5 half as much again)
    std::map<std::string, float> material;
    std::map<std::string, std::array<std::array<float, 10>, 3>> curve;  // (the lead, 2026-12-16: a material's own gains, on top of the blanket ones)
    std::unordered_map<std::uint32_t, std::array<std::array<float, 10>, 3>> texture;  // (and one texture's own, by its name's hash, on top of both)
};
std::mutex g_grade_mutex;
std::shared_ptr<const Grade> g_grade = std::make_shared<Grade>();

std::shared_ptr<const Grade> read_grade(const std::string &path) {
    auto g = std::make_shared<Grade>();
    std::ifstream in(path);
    std::string line;
    const auto value = [](std::istringstream &w, float low, float high, float &out) {
        float v = 0;
        if (w >> v && std::isfinite(v)) out = std::clamp(v, low, high) / 100.0f;
    };
    while (std::getline(in, line)) {
        std::istringstream w(line);
        std::string key;
        if (!(w >> key) || key[0] == '#') continue;
        if (key == "look") {
            std::string name;
            w >> name;
            if (name.size() <= 40 && std::all_of(name.begin(), name.end(), [](unsigned char ch) { return std::isalnum(ch) || ch == '_' || ch == '-'; })) g->look = name;
        } else if (key == "shadows") value(w, 0, 150, g->shadows);
        else if (key == "ea_shadow") {
            ground_sun::Place p{};
            if (w >> p.x >> p.y >> p.radius && std::isfinite(p.x + p.y + p.radius) && g->eas.size() < 256) g->eas.push_back(p);
        } else if (key == "strength") value(w, 0, 1000, g->strength);
        else if (key == "smooth") { int v = 1; if (w >> v) g->smooth = v != 0; }
        else if (key == "limit") { float v = 0; value(w, 0, 1000, v); g->limit = std::log1p(v); }
        else if (key == "blue_limit") { float v = 0; value(w, 0, 1000, v); g->blue = std::log1p(v); }
        else if (key == "material") { std::string name; float v = 1; if (w >> name) value(w, 0, 1000, v), g->material[name] = v; }
        else if (key == "texture") {  // texture <hash> <red | green | blue> ten numbers
            std::string hash, c;
            if (w >> hash >> c && (c == "red" || c == "green" || c == "blue"))
                for (float &v : g->texture[static_cast<std::uint32_t>(std::strtoul(hash.c_str(), nullptr, 16))][c == "red" ? 0 : c == "green" ? 1 : 2]) value(w, -90, 300, v);
        }
        else if (key == "curve") {  // curve <material> <red | green | blue> ten numbers
            std::string name, c;
            if (w >> name >> c && (c == "red" || c == "green" || c == "blue"))
                for (float &v : g->curve[name][c == "red" ? 0 : c == "green" ? 1 : 2]) value(w, -90, 300, v);
        }
        else if (key == "red" || key == "green" || key == "blue")
            for (float &v : g->gain[key == "red" ? 0 : key == "green" ? 1 : 2]) value(w, -90, 300, v);
    }
    return g;
}

// What is drawn is chosen by files alone, no build (the lead, 2026-12-16: "a simple switch ... like a folder"): NFS_BAKE_DIR holds one folder a
// lighting (<look>/route<N>.bake.bin), tuning/bake/route<N>.txt (NFS_BAKE_TUNE: another folder) says which one and its corrections
void tick() {
    if (!modern_mode::on()) return;
    // (Extras > Test Map n, test_maps.hpp) without NFS_BAKE_DIR the bake acts only in a test map's race, by that map's own folder; with it, as before:
    // every track with a file in tuning/bake, and a test map still by its own
    const std::string &dir = native::test_maps::looks();
    static const std::string usual = [] { const char *e = std::getenv("NFS_BAKE_TUNE"); return std::string(e && *e ? e : native::paths::data("tuning/bake")); }();
    static std::chrono::steady_clock::time_point next{};
    static std::filesystem::file_time_type seen{};
    static std::uint32_t have = 0;
    static std::string look;
    static int had_map = 0;
    const int map = native::test_maps::session();
    if (map != had_map) {  // into or out of a test map: nothing kept from the other
        if (have) {
            ground_sun::choose(have, 0.0f, {});
            {
                std::lock_guard lock(g_pack_mutex);
                g_pack = nullptr;
            }
            g_generation.fetch_add(2, std::memory_order_relaxed);
        }
        had_map = map, have = 0, seen = {}, look.clear();
    }
    if (dir.empty() || !(map || native::test_maps::everywhere())) return;
    const std::string tune = map ? native::test_maps::folder() : usual;
    const std::uint32_t info = guest::rd<std::uint32_t>(game::CurrentTrackInfo);
    const std::uint32_t route = info ? guest::rd<std::uint8_t>(info + 0x41) : 0;
    const auto now = std::chrono::steady_clock::now();
    if (!route || (route == have && now < next)) return;
    next = now + std::chrono::milliseconds(300);
    const std::string path = tune + "/route" + std::to_string(route) + ".txt";
    std::error_code ec;
    auto t = std::filesystem::last_write_time(path, ec);
    if (ec) t = {};  // (no settings: EA's colours)
    if (route == have && t == seen) return;
    seen = t;
    auto g = read_grade(path);
    if (route != have || g->look != look) {
        auto pack = g->look.empty() || g->look == "ea" ? nullptr : read_pack(dir + "/" + g->look + "/route" + std::to_string(route) + ".bake.bin", route);
        std::lock_guard lock(g_pack_mutex);
        g_pack = std::move(pack);
    }
    have = route, look = g->look;
    ground_sun::choose(route, look.empty() || look == "ea" ? 0.0f : g->shadows, g->eas);
    std::fprintf(stderr, "[bake] track %u: %s, strength %.0f %%\n", route, look.empty() ? "ea" : look.c_str(), g->strength * 100.0f);
    {
        std::lock_guard lock(g_grade_mutex);
        g_grade = std::move(g);
    }
    g_generation.fetch_add(2, std::memory_order_relaxed);
}

static void colours(SolidMesh &mesh) {
    const auto pack = current();
    if (!pack) return;
    const auto it = pack->models.find(mesh.name_hash);
    if (it == pack->models.end()) return;
    const auto grade = [] { std::lock_guard lock(g_grade_mutex); return g_grade; }();
    const auto luma = [](const float *c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; };
    std::vector<std::vector<colour_smooth::Colour>> soft;
    if (grade->smooth) {  // (the pack's strips alone: the shadow overlays and the sky are not in it)
        std::vector<char> use(mesh.strips.size());
        for (std::size_t n = 0; n < use.size(); ++n)
            use[n] = std::any_of(it->second.begin(), it->second.end(), [&](const Strip &s) { return static_cast<int>(s.entry) == mesh.strips[n].entry && s.tint.size() == mesh.strips[n].vertices.size() * 3; });
        soft = colour_smooth::smooth(mesh, use);
    }
    for (StripMesh &strip : mesh.strips)
        for (const Strip &s : it->second) {
            if (static_cast<int>(s.entry) != strip.entry || s.tint.size() != strip.vertices.size() * 3) continue;
            const std::string &kind = pack->kinds[s.kind];
            const auto part = grade->material.find(kind);
            const auto own = grade->curve.find(kind);
            const auto one = grade->texture.find(strip.texture_hash);
            const float strength = grade->strength * (part == grade->material.end() ? 1.0f : part->second);
            for (std::size_t k = 0; k < strip.vertices.size(); ++k) {
                Vertex &v = strip.vertices[k];
                float ea[3] = {v.r / 128.0f, v.g / 128.0f, v.b / 128.0f};
                if (!soft.empty())
                    for (std::size_t n = 0; n < 3; ++n) ea[n] = soft[static_cast<std::size_t>(&strip - mesh.strips.data())][k][n] / 128.0f;
                float t[3], most = 0, c[3];
                for (std::size_t n = 0; n < 3; ++n) t[n] = s.tint[k * 3 + n] * strength, most = std::max(most, std::fabs(t[n]));
                float held = grade->limit > 0 && most > grade->limit ? grade->limit / most : 1.0f;
                if (grade->blue > 0 && (t[2] - t[0]) * held > grade->blue) held = grade->blue / (t[2] - t[0]);
                const float level = std::clamp(luma(ea) / 1.94f * 10.0f - 1.0f, 0.0f, 9.0f);  // (the ten steps: 10 % .. 100 % of the brightest light)
                const std::size_t low = std::min<std::size_t>(static_cast<std::size_t>(level), 8);
                const float between = level - static_cast<float>(low);
                for (std::size_t n = 0; n < 3; ++n)
                    c[n] = ea[n] * std::exp(t[n] * held) * (1.0f + grade->gain[n][low] * (1.0f - between) + grade->gain[n][low + 1] * between);
                if (own != grade->curve.end())
                    for (std::size_t n = 0; n < 3; ++n) c[n] *= 1.0f + own->second[n][low] * (1.0f - between) + own->second[n][low + 1] * between;
                if (one != grade->texture.end())
                    for (std::size_t n = 0; n < 3; ++n) c[n] *= 1.0f + one->second[n][low] * (1.0f - between) + one->second[n][low + 1] * between;
                const float back = luma(ea) / std::max(luma(c), 1e-6f);  // (EA's brightness kept)
                // (the lead, 2026-12-16: "in 10 bit") the picture is in 16-bit floats, a vertex's bytes were the coarse step: the same colour in 10 bits too
                const auto ten = [&](int n) { return static_cast<std::uint32_t>(std::clamp(c[n] * back * 128.0f / 255.0f * 1023.0f + 0.5f, 0.0f, 1023.0f)); };
                v.bones = 0x80000000u | ten(0) | ten(1) << 10 | ten(2) << 20;
                // (r, g, b stay EA's: the cars' light is tinted by how far the two are apart round them, rt_probe_shade)
            }
            break;
        }
}

void apply(SolidMesh &mesh) {
    if (generation() & 1u) return;
    colours(mesh);
    if (!ground_sun::ground(mesh.name_hash, ~0u)) return;
    for (StripMesh &strip : mesh.strips) {  // (the ground that takes the baked shadows: bit 30 beside the 10-bit colour, EA's where there is none)
        if (!ground_sun::ground(mesh.name_hash, static_cast<std::uint32_t>(strip.entry))) continue;
        const auto ten = [](std::uint8_t v) { return static_cast<std::uint32_t>(v * 1023.0f / 255.0f + 0.5f); };
        for (Vertex &v : strip.vertices) {
            if (!(v.bones & 0x80000000u)) v.bones = 0x80000000u | ten(v.r) | ten(v.g) << 10 | ten(v.b) << 20;
            v.bones |= 0x40000000u;
        }
    }
}

}  // namespace native::color_bake
