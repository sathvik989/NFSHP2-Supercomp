// Extras > Test Map 1 / 2 / 3 (test_maps.hpp)

#include "test_maps.hpp"

#include "gpu_renderer.hpp"
#include "paths.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

namespace native::test_maps {

namespace {

constexpr int kTrack[kCount] = {46, 63, 66};
std::atomic<int> g_session{0};

const std::string &folder_of(int map) {
    static const std::array<std::string, kCount + 1> dirs = [] {
        std::array<std::string, kCount + 1> r;
        for (int n = 1; n <= kCount; ++n) r[static_cast<std::size_t>(n)] = std::string(native::paths::data("tuning/test_maps")) + "/" + std::to_string(n) + "_" + std::to_string(kTrack[n - 1]);
        return r;
    }();
    return dirs[static_cast<std::size_t>(map >= 1 && map <= kCount ? map : 0)];
}

}  // namespace

int track(int map) { return map >= 1 && map <= kCount ? kTrack[map - 1] : 0; }
int session() { return g_session.load(std::memory_order_relaxed); }
void set_session(int map) {
    const int now = map >= 1 && map <= kCount ? map : 0;
    // (the lead 2026-12-23: World Shadows' row cut) a test map's own world shadows on while it runs, off after (live: gpu_renderer.cpp)
    if (g_session.load(std::memory_order_relaxed) != now) native::set_live("NFS_RT_WORLD_SHADOWS", now != 0);
    if (g_session.exchange(now, std::memory_order_relaxed) != now) std::fprintf(stderr, now ? "[test map] %d: its look from %s\n" : "[test map] over%.0d%s\n", now, now ? folder_of(now).c_str() : "");
}
std::string folder() { return folder_of(session()); }
std::string file(const char *name) {
    const int map = session();
    if (!map) return {};
    std::string path = folder_of(map) + "/" + name;
    std::error_code ec;
    return std::filesystem::exists(path, ec) ? path : std::string();
}
bool everywhere() {
    static const bool v = [] { const char *e = std::getenv("NFS_BAKE_DIR"); return e && *e; }();
    return v;
}
const std::string &looks() {
    static const std::string dir = [] {
        if (const char *e = std::getenv("NFS_BAKE_DIR"); e && *e) return std::string(e);
        std::string own = native::paths::data("bakes/looks");
        std::error_code ec;
        return std::filesystem::is_directory(own, ec) ? own : std::string();
    }();
    return dir;
}

}  // namespace native::test_maps
