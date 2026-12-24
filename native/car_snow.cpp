#include "car_snow.hpp"

#include "solid_geometry.hpp"
#include "weather.hpp"

#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>

namespace native::car_snow {
namespace {

struct Painted {
    std::string path;
    std::filesystem::file_time_type when{};
    std::array<float, 3> scale{1, 1, 1}, offset{0, 0, 0};
    std::vector<std::uint32_t> words;  // (empty: not read)
    int at = -1;                       // its slot
    bool up = false, changed = false;  // the slot holds it; to be written again
    bool wanted = false, bad = false;  // a car on the screen wears it (only then its file is read); not such a file
    std::uint64_t used = 0;
};
std::mutex g_lock;
std::unordered_map<std::uint32_t, std::uint32_t> g_names;  // a key -> its file's (a game car's four levels of detail are one)
std::unordered_map<std::uint32_t, Painted> g_painted;
std::atomic<bool> g_any{false}, g_wanted{false};  // (g_wanted: one to be read)
std::uint64_t g_clock = 0;

std::uint32_t name_hash(const std::string &s) {  // (the game's bStringHash)
    std::uint32_t h = 0xFFFFFFFFu;
    for (const char c : s) h = h * 33u + static_cast<std::uint8_t>(c);
    return h;
}
// the file: "NFSSNOW1", 3 u32 the grid's sizes, 3 floats its first cell's place (forward, left, up), 3 floats a cell's sides, a byte a cell (along, then across, then up)
bool read(Painted &p) {
    std::ifstream f(p.path, std::ios::binary);
    char head[8 + 12 + 24];
    if (!f.read(head, sizeof head) || std::memcmp(head, "NFSSNOW1", 8) != 0) return false;
    std::uint32_t n[3];
    float lo[3], side[3];
    std::memcpy(n, head + 8, 12), std::memcpy(lo, head + 20, 12), std::memcpy(side, head + 32, 12);
    for (int k = 0; k < 3; ++k)
        if (n[k] != kAcross[k] || !(side[k] > 0.001f && side[k] < 1.0f)) return false;
    std::vector<std::uint32_t> w(kSlotWords);
    if (!f.read(reinterpret_cast<char *>(w.data() + kHead), kCells)) return false;
    for (std::size_t k = 0; k < 3; ++k) {
        w[k] = std::bit_cast<std::uint32_t>(p.scale[k] / side[k]);
        w[k + 4] = std::bit_cast<std::uint32_t>((p.offset[k] - lo[k]) / side[k]);
    }
    p.words = std::move(w);
    return true;
}
void take(Painted &p) {
    p.wanted = true;
    if (!read(p)) {
        std::fprintf(stderr, "[snow] %s: not a painted snow file\n", p.path.c_str());
        p.words.clear(), p.bad = true;
        return;
    }
    p.changed = true;
    std::fprintf(stderr, "[snow] painted snow from %s\n", p.path.c_str());
}
void see(std::uint32_t key, const std::string &his, const std::string &automatic, const std::array<float, 3> &scale, const std::array<float, 3> &offset) {
    std::error_code ec;
    std::string path = his;
    auto when = std::filesystem::last_write_time(path, ec);
    if (ec) path = automatic, when = std::filesystem::last_write_time(path, ec);
    const auto it = g_painted.find(key);
    if (ec) {
        if (it != g_painted.end()) g_painted.erase(it);  // (taken away: the shader's own coat again, or none)
        return;
    }
    if (it != g_painted.end() && it->second.when == when && it->second.path == path && it->second.scale == scale && it->second.offset == offset) return;
    Painted &p = g_painted[key];
    p.path = path, p.when = when, p.scale = scale, p.offset = offset, p.bad = false;
    if (p.wanted) take(p);  // (saved again while it is worn)
}

}  // namespace

bool look_now() {
    static int tick = 0;
    const bool wanted = g_wanted.exchange(false, std::memory_order_relaxed);
    return (tick++ % 30 == 0 || wanted) && native::weather::on() && native::weather::surface("X_SKIN1") == native::weather::kCarBody;
}

void look(const std::string &vanilla_folder, const std::string &auto_folder, const std::vector<Ours> &ours) {
    std::lock_guard lock(g_lock);
    for (const Ours &o : ours) g_names[our_key(o.type)] = our_key(o.type), see(our_key(o.type), o.path, o.automatic, o.scale, o.offset);
    std::error_code ec;
    static std::unordered_map<std::uint32_t, std::string> files;
    for (const std::string &folder : {vanilla_folder, auto_folder})
    for (const auto &e : std::filesystem::directory_iterator(folder, ec)) {
        const std::string n = e.path().filename().string();
        if (n.size() <= 13 || n.rfind("nfs_", 0) != 0 || n.compare(n.size() - 9, 9, "_SNOW.bin") != 0) continue;
        const std::string car = n.substr(4, n.size() - 13);
        const std::uint32_t key = name_hash(car + "_A");
        if (files.emplace(key, n).second)
            for (const char *level : {"_A", "_B", "_C", "_D"}) g_names[name_hash(car + level)] = key;
    }
    for (const auto &[key, path] : files) see(key, vanilla_folder + "/" + path, auto_folder + "/" + path, {1, 1, 1}, {0, 0, 0});
    for (auto &[key, p] : g_painted)
        if (p.wanted && p.words.empty() && !p.bad) take(p);
    g_any.store(!g_painted.empty(), std::memory_order_relaxed);
}

int slot(const SolidMesh &mesh) {
    if (!g_any.load(std::memory_order_relaxed)) return 0;
    std::lock_guard lock(g_lock);
    const auto name = g_names.find(mesh.snow_key ? mesh.snow_key : mesh.name_hash);
    if (name == g_names.end()) return 0;
    const auto it = g_painted.find(name->second);
    if (it == g_painted.end() || it->second.bad) return 0;
    Painted &p = it->second;
    if (p.words.empty()) {  // (read by the game thread at its next frame)
        p.wanted = true, g_wanted.store(true, std::memory_order_relaxed);
        return 0;
    }
    p.used = ++g_clock;
    if (p.at < 0) {  // (a free slot, else the one longest not drawn)
        std::array<Painted *, kSlots> holds{};
        for (auto &[key, o] : g_painted)
            if (o.at >= 0) holds[static_cast<std::size_t>(o.at)] = &o;
        std::size_t best = 0;
        for (std::size_t k = 0; k < kSlots; ++k) {
            if (!holds[k]) {
                best = k;
                break;
            }
            if (holds[k]->used < holds[best]->used) best = k;
        }
        if (holds[best]) holds[best]->at = -1, holds[best]->up = false;
        p.at = static_cast<int>(best), p.changed = true;
    }
    return p.up ? p.at + 1 : 0;
}

bool next_upload(Upload &out) {
    if (!g_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard lock(g_lock);
    for (auto &[key, p] : g_painted)
        if (p.changed && p.at >= 0 && !p.words.empty()) {
            out.slot = static_cast<std::uint32_t>(p.at), out.words = p.words;
            p.changed = false, p.up = true;
            return true;
        }
    return false;
}

}  // namespace native::car_snow
