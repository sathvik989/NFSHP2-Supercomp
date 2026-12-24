// NFS_GS_LEFTOVER_LOG=1 (leftover.hpp): what still reaches the emulated GS, per tick, once a second.
//
//   [gs-leftover] frame F, T ticks, per tick: emulated prims P (path 1 a, path 2 b, path 3 c, unknown d) |
//                 reloads R (reason n, ...) | resolves S (reason n, ...) | display read-outs D
//   [gs-leftover]   emulated by texture: path/TBP/PSM -> FBP n, ... (the 6 largest, per tick)
//   [gs-leftover]   fallbacks per tick: hook "why" caller n, ... (the 8 largest)
//
// Reload reasons say what made the rows stale since the surface's last reload (several can add up in one reload);
// resolve reasons say what needed GS memory current. The aim in a race: no emulated primitives, no fallbacks, and only
// the reloads / resolves the display read-out needs.

#include "leftover.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/gs_prims.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace native::leftover {

namespace {

const char *const kReasonNames[kReasons] = {"other",  "draw texture", "draw frame",  "draw Z",          "upload",         "copy source", "copy dest",
                                            "download", "display",    "new surface", "grown",          "native overlap", "surface overlap"};
const char *const kHookNames[kHooks] = {"eModel::Render", "RenderStrips (skinned)", "eAttachDirectData", "ePoly::Render", "ePoly::Render3D",
                                        "eEndStrip", "CreateEnvMap", "fog / depth of field", "eDmaDataList::AddData raw", "eAttachDownsampleSprite"};

std::atomic<std::uint64_t> g_prims[4], g_ops[kOps], g_op_reasons[kOps][kReasons];
std::mutex g_by_texture_mutex;
std::map<std::tuple<int, std::uint32_t, std::uint32_t, std::uint32_t>, std::uint64_t> g_by_texture;  // path, TBP, PSM, FBP

struct FallbackKey {
    unsigned hook;
    const char *why;
    std::uint32_t caller;
    bool operator<(const FallbackKey &o) const { return std::tie(hook, why, caller) < std::tie(o.hook, o.why, o.caller); }
};
std::map<FallbackKey, std::uint64_t> g_fallbacks;  // EE thread only
std::uint64_t g_fallbacks_per_hook[kHooks] = {};
std::uint64_t g_ticks = 0;
std::chrono::steady_clock::time_point g_second = std::chrono::steady_clock::now();

void primitive(const ps2::gs::gpu::EmulatedPrim &p) {
    g_prims[p.path >= 1 && p.path <= 3 ? p.path : 0].fetch_add(1, std::memory_order_relaxed);
    const std::uint32_t tbp = static_cast<std::uint32_t>(p.tex0) & 0x3FFFu, psm = static_cast<std::uint32_t>(p.tex0 >> 20) & 0x3Fu;
    const std::uint32_t fbp = static_cast<std::uint32_t>(p.frame) & 0x1FFu;
    std::lock_guard lock(g_by_texture_mutex);
    ++g_by_texture[{p.path, tbp, psm, fbp}];
}

const bool g_installed = [] {
    if (on()) ps2::gs::gpu::set_primitive_hook(primitive);
    return true;
}();

std::string reasons(unsigned op, double n) {
    std::string out;
    char item[64];
    for (unsigned r = 0; r < kReasons; ++r)
        if (const std::uint64_t k = g_op_reasons[op][r].exchange(0)) {
            std::snprintf(item, sizeof item, "%s%s %.2f", out.empty() ? "" : ", ", kReasonNames[r], static_cast<double>(k) / n);
            out += item;
        }
    return out.empty() ? "" : " (" + out + ")";
}

}

bool on() {
    static const bool value = [] {
        const char *v = std::getenv("NFS_GS_LEFTOVER_LOG");
        return v && *v && *v != '0';
    }();
    return value;
}

void surface_op(Op op, unsigned reason_mask) {
    if (!on()) return;
    g_ops[op].fetch_add(1, std::memory_order_relaxed);
    for (unsigned r = 0; r < kReasons; ++r)
        if (reason_mask & (1u << r)) g_op_reasons[op][r].fetch_add(1, std::memory_order_relaxed);
}

void fallback(Hook hook, const char *why, std::uint32_t caller) {
    if (!on()) return;
    ++g_fallbacks[FallbackKey{hook, why ? why : "?", caller}];
    ++g_fallbacks_per_hook[hook];
}

// (H127, phase 2's inventory) NFS_TEX_LOG=1: what the game's texture downloader (eTextureDownloader TextureDownloader) sends
// to GS memory, once a second: its own counters for the last frame (Prev*: textures, palettes, their bytes, batches, syncs) per
// tick, and the textures on its lists (DownloadingTextureList's eActiveTexture -> TextureInfo; StaticTextureList's
// eStaticTexture) by texture pack - read only
void textures() {
    static const bool on = [] { const char *v = std::getenv("NFS_TEX_LOG"); return v && *v == '1'; }();
    if (!on) return;
    using guest::rd;
    const std::uint32_t d = game::TextureDownloader;
    static std::uint64_t ticks = 0, sums[8] = {};
    static std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> packs;  // pack -> (textures seen, their bytes)
    static std::map<std::string, std::uint64_t> statics;
    static std::uint64_t listed = 0;
    static auto second = std::chrono::steady_clock::now();
    static const std::uint32_t kPrev[8] = {0x234, 0x23C, 0x244, 0x24C, 0x254, 0x25C, 0x26C, 0x274};  // textures palettes tbytes pbytes unaligned <8k syncs batches
    ++ticks;
    for (int k = 0; k < 8; ++k) sums[k] += static_cast<std::uint32_t>(rd<std::int32_t>(d + kPrev[k]));
    const auto pack_of = [](std::uint32_t ti) {
        const std::uint32_t pack = rd<std::uint32_t>(ti + 0x88);
        std::string name = "(no pack)";
        if (pack) {
            char b[33] = {};
            for (int i = 0; i < 32; ++i) b[i] = static_cast<char>(rd<std::uint8_t>(pack + 0x8 + static_cast<std::uint32_t>(i)));
            name = b;
        }
        return name;
    };
    const auto walk = [&](std::uint32_t list, auto &&each) {
        std::uint32_t n = rd<std::uint32_t>(list);
        for (int guard = 0; n && n != list && guard < 4096; ++guard, n = rd<std::uint32_t>(n)) each(n);
    };
    walk(d + 0x20, [&](std::uint32_t at) {
        const std::uint32_t ti = rd<std::uint32_t>(at + 0x8);
        if (!ti) return;
        auto &e = packs[pack_of(ti)];
        ++e.first, e.second += static_cast<std::uint32_t>(rd<std::int32_t>(ti + 0x38) + rd<std::int32_t>(ti + 0x3C));
        ++listed;
    });
    walk(d + 0x2C, [&](std::uint32_t at) {
        const std::uint32_t ti = rd<std::uint32_t>(at + 0x8);
        if (!ti) return;
        char b[25] = {};
        for (int i = 0; i < 24; ++i) b[i] = static_cast<char>(rd<std::uint8_t>(ti + 0x8 + static_cast<std::uint32_t>(i)));
        ++statics[pack_of(ti) + "/" + b];
    });
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - second).count() < 1.0) return;
    second = now;
    const double n = static_cast<double>(ticks);
    std::fprintf(stderr, "[tex] frame %llu, %llu ticks, per tick: textures %.1f palettes %.1f, bytes %.0f + %.0f, unaligned %.1f, <8k %.1f, syncs %.1f, batches %.1f;"
                 " on the downloading list %.1f\n", static_cast<unsigned long long>(ps2::frame_count()), static_cast<unsigned long long>(ticks),
                 sums[0] / n, sums[1] / n, sums[2] / n, sums[3] / n, sums[4] / n, sums[5] / n, sums[6] / n, sums[7] / n, listed / n);
    std::string line = "[tex]   by pack (per tick, textures / KB):";
    for (const auto &[name, e] : packs) {
        char part[96];
        std::snprintf(part, sizeof part, " %s %.1f / %.1f;", name.c_str(), e.first / n, e.second / n / 1024.0);
        line += part;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    line = "[tex]   static:";
    for (const auto &[name, c] : statics) line += " " + name + " " + std::to_string(c / ticks) + ";";
    std::fprintf(stderr, "%s\n", line.c_str());
    ticks = 0, listed = 0;
    for (std::uint64_t &v : sums) v = 0;
    packs.clear(), statics.clear();
}

void frame() {
    textures();
    if (!on()) return;
    ++g_ticks;
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - g_second).count() < 1.0) return;
    g_second = now;
    const double n = static_cast<double>(g_ticks);
    g_ticks = 0;
    std::uint64_t p[4];
    for (int k = 0; k < 4; ++k) p[k] = g_prims[k].exchange(0);
    const std::uint64_t reloads = g_ops[kReload].exchange(0), resolves = g_ops[kResolve].exchange(0), displays = g_ops[kDisplayOut].exchange(0);
    std::fprintf(stderr,
                 "[gs-leftover] frame %llu, %.0f ticks, per tick: emulated prims %.1f (path 1 %.1f, path 2 %.1f, path 3 %.1f, unknown %.1f) | reloads %.2f%s | "
                 "resolves %.2f%s | display read-outs %.2f\n",
                 static_cast<unsigned long long>(ps2::frame_count()), n, static_cast<double>(p[0] + p[1] + p[2] + p[3]) / n, p[1] / n, p[2] / n, p[3] / n,
                 p[0] / n, reloads / n, reasons(kReload, n).c_str(), resolves / n, reasons(kResolve, n).c_str(), displays / n);
    std::map<std::tuple<int, std::uint32_t, std::uint32_t, std::uint32_t>, std::uint64_t> by_texture;
    {
        std::lock_guard lock(g_by_texture_mutex);
        by_texture.swap(g_by_texture);
    }
    if (!by_texture.empty()) {
        std::vector<std::pair<std::uint64_t, std::tuple<int, std::uint32_t, std::uint32_t, std::uint32_t>>> top;
        for (const auto &[key, count] : by_texture) top.emplace_back(count, key);
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        std::string line = "[gs-leftover]   emulated by texture (path/TBP/PSM -> FBP, per tick):";
        char item[96];
        for (std::size_t i = 0; i < top.size() && i < 6; ++i) {
            const auto &[path, tbp, psm, fbp] = top[i].second;
            std::snprintf(item, sizeof item, " %d/%04X/%02X -> %03X %.1f", path, tbp, psm, fbp, static_cast<double>(top[i].first) / n);
            line += item;
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }
    if (!g_fallbacks.empty()) {
        std::vector<std::pair<std::uint64_t, FallbackKey>> top;
        for (const auto &[key, count] : g_fallbacks) top.emplace_back(count, key);
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        std::string line = "[gs-leftover]   fallbacks per tick:";
        char item[192];
        for (unsigned h = 0; h < kHooks; ++h)
            if (g_fallbacks_per_hook[h]) {
                std::snprintf(item, sizeof item, " %s %.2f;", kHookNames[h], static_cast<double>(g_fallbacks_per_hook[h]) / n);
                line += item;
            }
        line += " largest:";
        for (std::size_t i = 0; i < top.size() && i < 8; ++i) {
            const FallbackKey &k = top[i].second;
            std::snprintf(item, sizeof item, " %s \"%s\" ra %08X %.2f,", kHookNames[k.hook], k.why, k.caller, static_cast<double>(top[i].first) / n);
            line += item;
        }
        std::fprintf(stderr, "%s\n", line.c_str());
        g_fallbacks.clear();
        for (auto &x : g_fallbacks_per_hook) x = 0;
    }
}

}
