// H120: the cars' skins with sharp panel lines (Modern mode). See panel_skins.hpp.
#include "panel_skins.hpp"
#include "paths.hpp"

#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>

#include "game/game.hpp"
#include "modern_mode.hpp"

namespace native::panel_skins {

namespace {

bool wanted() {
    static const bool on = [] {
        // (retired 2026-11-26, the lead: "retire the texture changes and the RT bumpmapping changes for now" - off unless
        // NFS_PANEL_LINES=1 or NFS_TEXTURE_PACK=1 (H122, parked))
        const char *v = std::getenv("NFS_PANEL_LINES"), *p = std::getenv("NFS_TEXTURE_PACK");
        return game::kRelease && ((v && *v == '1') || (p && *p == '1'));
    }();
    return on && modern_mode::on();
}

bool log_on() {  // NFS_PANEL_LOG=1: each car skin uploaded, swapped or why not
    static const bool on = [] { const char *v = std::getenv("NFS_PANEL_LOG"); return v && *v && *v != '0'; }();
    return on;
}

// (H122) the folders read: the sharp car skins (H120; NFS_PANEL_LINES=1) and the texture pack (scripts/texture_pack.py:
// waifu2x 4x; NFS_TEXTURE_PACK=1), the same file format (the pack's without a normal map). A texture in both: the skins'
std::vector<std::string> folders() {
    std::vector<std::string> out;
    const char *v = std::getenv("NFS_PANEL_LINES"), *p = std::getenv("NFS_TEXTURE_PACK");
    if (v && *v == '1') {
        const char *d = std::getenv("NFS_PANEL_CACHE");
        out.push_back(d && *d ? d : native::paths::data("export/panel_cache/release"));
    }
    if (p && *p == '1') {
        const char *d = std::getenv("NFS_TEXTURE_PACK_DIR");
        out.push_back(d && *d ? d : native::paths::data("export/texture_pack/release_n-1"));  // (waifu2x -n -1, no denoise: the lead's pick)
    }
    return out;
}

struct File {
    std::uint64_t content = 0;  // FNV-1a 64 of the game's texels (before the GS padding)
    std::string path;
    int w = 0, h = 0;  // the 4x picture's size (unpadded)
    std::weak_ptr<const Swap> loaded;  // (held by the uploads; ~45 MB a 512 x 512 skin with its levels)
    bool failed = false;
};

std::mutex g_m;
bool g_indexed = false;
std::unordered_map<std::uint32_t, std::vector<File>> g_files;  // name hash -> its paints' files (index.txt)
std::vector<SwapRef> g_recent;  // the last few kept: a texture decoded again (track streaming) does not read its file again

void index() {
    g_indexed = true;
    for (const std::string &folder : folders()) {
    std::ifstream in(folder + "/index.txt");
    if (!in) {
        std::fprintf(stderr, "[panel] no %s/index.txt (scripts/panel_cache.py / texture_pack.py): those textures as the game has them\n", folder.c_str());
        continue;
    }
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream s(line);
        std::string hash, key;
        if (!(s >> hash >> key) || key.size() != 8 + 1 + 16) continue;
        File f;
        f.content = std::strtoull(key.c_str() + 9, nullptr, 16);
        f.path = folder + "/" + key + ".pnl";
        g_files[static_cast<std::uint32_t>(std::strtoul(hash.c_str(), nullptr, 16))].push_back(std::move(f));
        ++n;
    }
    std::fprintf(stderr, "[panel] %d 4x textures in %s\n", n, folder.c_str());
    }
}

std::uint64_t fnv(const DecodedTexture &im, int w, int h) {
    std::uint64_t x = 0xCBF29CE484222325ull;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t *row = im.rgba.data() + static_cast<std::size_t>(y) * im.width * 4;
        for (int i = 0; i < w * 4; ++i) x = (x ^ row[i]) * 0x100000001B3ull;
    }
    return x;
}

bool inflate_to(const std::vector<std::uint8_t> &z, std::vector<std::uint8_t> &out, std::size_t size) {
    out.resize(size);
    uLongf n = static_cast<uLongf>(size);
    return uncompress(out.data(), &n, z.data(), static_cast<uLong>(z.size())) == Z_OK && n == size;
}

// the picture (w x h) padded to (W x H) by repeating its last row / column, as prepare_texture pads the game's
std::vector<std::uint8_t> pad(const std::vector<std::uint8_t> &px, int w, int h, int W, int H) {
    std::vector<std::uint8_t> out(static_cast<std::size_t>(W) * H * 4);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            std::memcpy(&out[(static_cast<std::size_t>(y) * W + x) * 4], &px[(static_cast<std::size_t>(std::min(y, h - 1)) * w + std::min(x, w - 1)) * 4], 4);
    return out;
}

// the next mip level: each texel the mean of four (the GS size is a power of two, so every level halves evenly)
std::vector<std::uint8_t> halve(const std::vector<std::uint8_t> &px, int w, int h) {
    const int W = std::max(1, w / 2), H = std::max(1, h / 2);
    std::vector<std::uint8_t> out(static_cast<std::size_t>(W) * H * 4);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            for (int c = 0; c < 4; ++c) {
                const auto at = [&](int xx, int yy) { return px[(static_cast<std::size_t>(std::min(yy, h - 1)) * w + std::min(xx, w - 1)) * 4 + c]; };
                out[(static_cast<std::size_t>(y) * W + x) * 4 + c] =
                    static_cast<std::uint8_t>((at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1) + 2) / 4);
            }
    return out;
}

// (H122) a level's alpha scaled so that as many texels pass an alpha test at `cut` as in level 0: averaging thins cut-outs
// (leaves, fences) toward the distance - the lead's R1s 2026-11-26 18:35, the trees softer than the game's
void keep_coverage(std::vector<std::uint8_t> &px, double want, int cut) {
    const std::size_t n = px.size() / 4;
    if (!n) return;
    const auto passing = [&](double k) {
        std::size_t c = 0;
        for (std::size_t i = 0; i < n; ++i) c += px[i * 4 + 3] * k > cut;
        return static_cast<double>(c) / n;
    };
    double lo = 0.25, hi = 4.0;
    for (int it = 0; it < 12; ++it) {
        const double mid = 0.5 * (lo + hi);
        (passing(mid) < want ? lo : hi) = mid;
    }
    const double k = 0.5 * (lo + hi);
    for (std::size_t i = 0; i < n; ++i) px[i * 4 + 3] = static_cast<std::uint8_t>(std::min(255.0, px[i * 4 + 3] * k + 0.5));
}

SwapRef load(File &f, const DecodedTexture &image) {
    std::ifstream in(f.path, std::ios::binary);
    char magic[4];
    std::uint32_t hdr[4];
    if (!in.read(magic, 4) || std::memcmp(magic, "PNL1", 4) != 0 || !in.read(reinterpret_cast<char *>(hdr), sizeof hdr)) return nullptr;
    const int w = static_cast<int>(hdr[0]), h = static_cast<int>(hdr[1]);
    std::vector<std::uint8_t> zs(hdr[2]), zn(hdr[3]);  // (the texture pack's: no normal map, hdr[3] 0)
    if (!in.read(reinterpret_cast<char *>(zs.data()), zs.size()) || !in.read(reinterpret_cast<char *>(zn.data()), zn.size())) return nullptr;
    auto s = std::make_shared<Swap>();
    const int W = image.width * s->scale, H = image.height * s->scale;
    std::vector<std::uint8_t> sharp, normal;
    const std::size_t bytes = static_cast<std::size_t>(w) * h * 4;
    const bool has_normal = !zn.empty();
    if (!inflate_to(zs, sharp, bytes) || (has_normal && !inflate_to(zn, normal, bytes))) return nullptr;
    s->sharp.push_back(pad(sharp, w, h, W, H));
    if (has_normal) s->normal.push_back(pad(normal, w, h, W, H));
    s->width.push_back(W), s->height.push_back(H);
    // a cut-out texture (some texels clear, some solid; not the skins: their alpha is gloss): its coverage at level 0
    constexpr int kCut = 128;  // (GS 0x40 x 2: about where the game's alpha tests cut)
    double cover = -1.0;
    if (!has_normal) {
        std::size_t clear = 0, solid = 0, passing = 0;
        const std::vector<std::uint8_t> &l0 = s->sharp[0];
        for (std::size_t i = 3; i < l0.size(); i += 4) clear += l0[i] < 16, solid += l0[i] > 240, passing += l0[i] > kCut;
        if (clear * 50 > l0.size() / 4 && solid * 50 > l0.size() / 4) cover = static_cast<double>(passing) / (l0.size() / 4);
    }
    // (the lead 2026-11-26: "just make the damn textures and change them" - mips and anisotropy smoothed them into a mess) ONE
    // level, sampled as the texture it replaces; NFS_PANEL_MIPS=1: the mip levels (and the anisotropic sampler) again
    static const bool mips = [] { const char *e = std::getenv("NFS_PANEL_MIPS"); return e && *e == '1'; }();
    for (int lw = W, lh = H; mips && (lw > 1 || lh > 1); lw = std::max(1, lw / 2), lh = std::max(1, lh / 2)) {
        s->sharp.push_back(halve(s->sharp.back(), lw, lh));
        if (cover > 0.0) keep_coverage(s->sharp.back(), cover, kCut);
        if (has_normal) s->normal.push_back(halve(s->normal.back(), lw, lh));
        s->width.push_back(std::max(1, lw / 2)), s->height.push_back(std::max(1, lh / 2));
    }
    return s;
}

}

SwapRef find(const DecodedTexture &image) {
    if (!wanted() || image.rgba.empty()) return nullptr;
    std::lock_guard lock(g_m);
    if (!g_indexed) index();
    const auto it = g_files.find(image.name_hash);
    if (it == g_files.end()) return nullptr;
    std::map<std::pair<int, int>, std::uint64_t> hashed;  // (the game's unpadded size) -> its texels' hash
    for (File &f : it->second) {
        if (f.failed) continue;
        if (!f.w) {  // its size, from its header
            std::ifstream in(f.path, std::ios::binary);
            char magic[4];
            std::uint32_t hdr[2];
            if (!in.read(magic, 4) || std::memcmp(magic, "PNL1", 4) != 0 || !in.read(reinterpret_cast<char *>(hdr), sizeof hdr)) {
                f.failed = true;
                continue;
            }
            f.w = static_cast<int>(hdr[0]), f.h = static_cast<int>(hdr[1]);
        }
        const int w = f.w / 4, h = f.h / 4;  // (panel_lines.SCALE)
        if (w > image.width || h > image.height) continue;
        auto [at, fresh] = hashed.try_emplace({w, h}, 0);
        if (fresh) at->second = fnv(image, w, h);
        if (at->second != f.content) continue;
        SwapRef s = f.loaded.lock();
        if (!s) {
            s = load(f, image);
            if (!s) {
                f.failed = true;
                std::fprintf(stderr, "[panel] %s: not read\n", f.path.c_str());
                continue;
            }
            f.loaded = s;
            g_recent.push_back(s);
            if (g_recent.size() > 6) g_recent.erase(g_recent.begin());
        }
        // (the same skin padded to another GS size would need its own padding: not seen, every skin has one TextureInfo)
        if (s->width[0] != image.width * s->scale || s->height[0] != image.height * s->scale) continue;
        if (log_on()) std::fprintf(stderr, "[panel] %08X %dx%d: swapped (%dx%d)\n", image.name_hash, image.width, image.height, s->width[0], s->height[0]);
        return s;
    }
    if (log_on()) {
        std::fprintf(stderr, "[panel] %08X %dx%d: no file matches its texels (", image.name_hash, image.width, image.height);
        for (const auto &[size, h] : hashed) std::fprintf(stderr, " %dx%d %016llX", size.first, size.second, static_cast<unsigned long long>(h));
        std::fprintf(stderr, " )\n");
    }
    return nullptr;
}

}
