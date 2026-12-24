// (H157) the baked shadows' files, read and chosen: ground_sun.hpp; drawn in gpu_renderer.cpp (kGround)
#include "ground_sun.hpp"
#include "test_maps.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>

namespace native::ground_sun {
namespace {

// NFS_SHADOW_DIR: the folder; not set: "shadows" beside the lightings' (NFS_BAKE_DIR = bakes/looks -> bakes/shadows)
const std::string &folder() {
    static const std::string dir = [] {
        if (const char *e = std::getenv("NFS_SHADOW_DIR"); e && *e) return std::string(e);
        const std::string &b = native::test_maps::looks();  // (NFS_BAKE_DIR, else the data root's bakes/looks: the test maps)
        return !b.empty() ? (std::filesystem::path(b) / ".." / "shadows").string() : std::string();
    }();
    return dir;
}

struct Head {
    char magic[8];
    std::uint32_t route;
    float texel, corner[2];
    std::uint32_t across, rows, pages, pieces;
    float sun[3], shade[3];
};
static_assert(sizeof(Head) == 64);

bool good(const Head &h) {
    return std::memcmp(h.magic, "NFSSHAD2", 8) == 0 && h.texel > 0.01f && h.texel < 10 && h.across && h.rows && h.across <= 1024 && h.rows <= 1024 && h.pages <= kAcross * 128 && h.pieces < 1u << 20;
}

std::shared_ptr<const File> read(std::uint32_t route) {
    const std::string path = folder() + "/route" + std::to_string(route) + ".shadow.bin";
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return nullptr;
    auto out = std::make_shared<File>();
    Head h{};
    bool ok = std::fread(&h, sizeof h, 1, f) == 1 && good(h) && h.route == route && h.pages <= picture_rows() * kAcross;
    if (ok) {
        out->route = route, out->across = h.across, out->rows = h.rows, out->pages = h.pages, out->texel = h.texel;
        std::copy_n(h.corner, 2, out->corner), std::copy_n(h.sun, 3, out->sun), std::copy_n(h.shade, 3, out->shade);
        std::vector<std::array<std::uint32_t, 2>> pieces(h.pieces);
        ok = std::fread(pieces.data(), 8, pieces.size(), f) == pieces.size();
        for (const auto &p : pieces) out->strips[p[0]].push_back(p[1]);
        out->cells.resize(static_cast<std::size_t>(h.across) * h.rows);
        ok = ok && std::fread(out->cells.data(), 20, out->cells.size(), f) == out->cells.size();
        for (auto &c : out->cells)
            for (const std::size_t k : {0u, 2u}) {  // (a number in the file, a float in the table)
                std::int32_t page = 0;
                std::memcpy(&page, &c[k], 4);
                ok = ok && page >= -2 && page < static_cast<std::int32_t>(h.pages);
                c[k] = static_cast<float>(page);
            }
        out->picture.resize(static_cast<std::size_t>(h.pages) * kPage * kPage);
        ok = ok && std::fread(out->picture.data(), 1, out->picture.size(), f) == out->picture.size();
    }
    std::fclose(f);
    if (ok) {
        out->small.resize(static_cast<std::size_t>(h.pages) * 256);
        for (std::size_t p = 0; p < h.pages; ++p)
            for (std::size_t y = 0; y < 16; ++y)
                for (std::size_t x = 0; x < 16; ++x) {
                    std::uint32_t sum = 0;
                    for (std::size_t v = 0; v < 8; ++v)
                        for (std::size_t u = 0; u < 8; ++u) sum += out->picture[p * kPage * kPage + (y * 8 + v) * kPage + x * 8 + u];
                    out->small[p * 256 + y * 16 + x] = static_cast<std::uint8_t>(sum / 64);
                }
    }
    std::fprintf(stderr, "[shadow] %s: %s, %u pages\n", path.c_str(), ok ? "read" : "NOT READ (another route's, an older kind or damaged)", out->pages);
    return ok ? out : nullptr;
}

std::mutex g_m;
State g_state;
std::atomic<std::uint32_t> g_version{0};
std::atomic<bool> g_on{false};
bool g_shown = true;
std::atomic<const File *> g_done{nullptr};

}  // namespace

std::uint32_t picture_rows() {
    static const std::uint32_t rows = [] {
        std::uint32_t most = 0;
        std::error_code ec;
        if (folder().empty()) return most;
        for (const auto &e : std::filesystem::directory_iterator(folder(), ec)) {
            if (!e.path().string().ends_with(".shadow.bin")) continue;
            Head h{};
            if (std::FILE *f = std::fopen(e.path().string().c_str(), "rb")) {
                if (std::fread(&h, sizeof h, 1, f) == 1 && good(h)) most = std::max(most, (h.pages + kAcross - 1) / kAcross);
                std::fclose(f);
            }
        }
        return most;
    }();
    return rows;
}

bool possible() {
    static const bool v = [] {
        const char *r = std::getenv("NFS_RENDERER"), *m = std::getenv("NFS_MODE");
        return m && std::strcmp(m, "modern") == 0 && !(r && std::strcmp(r, "rust") == 0) && picture_rows() > 0;
    }();
    return v;
}

void choose(std::uint32_t route, float strength, std::vector<Place> eas) {
    if (!possible()) return;
    std::lock_guard lock(g_m);
    if (strength > 0 && (!g_state.file || g_state.file->route != route)) g_state.file = read(route);
    if (g_state.file && g_state.file->route != route) g_state.file = nullptr;
    g_state.strength = g_state.file ? strength : 0, g_state.eas = std::move(eas);
    g_on.store(g_shown && g_state.strength > 0, std::memory_order_relaxed);
    g_state.version = g_version.fetch_add(1, std::memory_order_release) + 1;
}

void show(bool ours) {
    if (!possible()) return;
    std::lock_guard lock(g_m);
    g_shown = ours;
    g_on.store(g_shown && g_state.strength > 0, std::memory_order_relaxed);
    g_state.version = g_version.fetch_add(1, std::memory_order_release) + 1;
}

State state() {
    std::lock_guard lock(g_m);
    State s = g_state;
    if (!g_shown) s.strength = 0;
    return s;
}
std::uint32_t version() { return g_version.load(std::memory_order_acquire); }
bool on() { return g_on.load(std::memory_order_relaxed); }
void picture_done(const File *file) { g_done.store(file, std::memory_order_release); }
bool ready() {
    if (!on()) return false;
    std::lock_guard lock(g_m);
    return g_state.file && g_done.load(std::memory_order_acquire) == g_state.file.get();
}

bool ground(std::uint32_t name_hash, std::uint32_t strip) {
    if (!on()) return false;
    std::lock_guard lock(g_m);
    if (!g_state.file) return false;
    const auto it = g_state.file->strips.find(name_hash);
    return it != g_state.file->strips.end() && (strip == ~0u || std::find(it->second.begin(), it->second.end(), strip) != it->second.end());
}

bool ours_at(float x, float y) {
    if (!on()) return false;
    std::lock_guard lock(g_m);
    return g_state.file && std::none_of(g_state.eas.begin(), g_state.eas.end(), [&](const Place &p) { return std::hypot(x - p.x, y - p.y) < p.radius; });
}

bool sun(float out[3]) {
    if (!ready()) return false;
    std::lock_guard lock(g_m);
    if (!g_state.file) return false;
    std::copy_n(g_state.file->sun, 3, out);
    return true;
}

float share(float x, float y, float z) {
    if (!ready() || !ours_at(x, y)) return 1;
    std::lock_guard lock(g_m);
    if (!g_state.file) return 1;
    const File &f = *g_state.file;
    const float side = (kPage - 8) * f.texel, u = (x - f.corner[0]) / side, v = (y - f.corner[1]) / side;
    if (!(u >= 0 && v >= 0 && u < static_cast<float>(f.across) && v < static_cast<float>(f.rows))) return 1;
    const auto &c = f.cells[static_cast<std::size_t>(v) * f.across + static_cast<std::size_t>(u)];
    const std::size_t level = c[2] != -1.0f && z < c[4] ? 2 : 0;
    float seen = 1;
    if (c[level] >= 0) {
        const auto at = [](float t) { return std::min<std::size_t>(static_cast<std::size_t>((t - std::floor(t)) * 15 + 0.5f), 15); };
        seen = static_cast<float>(f.small[static_cast<std::size_t>(c[level]) * 256 + at(v) * 16 + at(u)]) / 255.0f;
    } else if (c[level] == -2) seen = c[level + 1];
    return 1 - (1 - seen) * std::min(g_state.strength, 1.0f);
}

namespace { float g_car[3]{}; }  // (game thread)
void car_at(const float p[3]) { std::copy_n(p, 3, g_car); }
// (the lead, 2026-12-16: "keep the car's undershadow like before") the dark under the car whole, the long part away from it only as far as the sun
// reaches the ground there: in a tree's shade it would be a second shadow
float car_shadow(float x, float y, float z) {
    const float far = std::clamp((std::hypot(x - g_car[0], y - g_car[1]) - 2.4f) / 1.2f, 0.0f, 1.0f);  // (a car's corners are some 2.4 m from its middle)
    return 1 - far * (1 - share(x, y, z));
}

}  // namespace native::ground_sun
