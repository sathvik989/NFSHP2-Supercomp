// The button icons in place of the game's PS2 button pictures. See button_icons.hpp.
#include "button_icons.hpp"
#include "paths.hpp"

#include <zlib.h>

#include <algorithm>
#include <memory>
#include <filesystem>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "game/game.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

namespace native::button_icons {

namespace {

constexpr int kScale = 8;  // the picture over the game's (128 x 256 -> 1024 x 2048)
// (2026-12-25, the lead: a hitch and the sound running dry at the main menu after Start) rows 0 .. n - 1 shared out over the cores: a
// picture is 1024 x 2048 texels sampled one by one (~100 ms on one core, the render thread waiting for it); now a few ms
template <class F> void each_row(int n, const F &row) {
    const int k = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) - 2, 1, 8);
    if (k <= 1 || n < 64) { for (int y = 0; y < n; ++y) row(y); return; }
    std::vector<std::thread> threads;
    for (int t = 1; t < k; ++t) threads.emplace_back([&, t] { for (int y = n * t / k; y < n * (t + 1) / k; ++y) row(y); });
    for (int y = 0; y < n / k; ++y) row(y);
    for (std::thread &th : threads) th.join();
}

bool wanted() {
    static const bool on = [] { const char *v = std::getenv("NFS_BUTTON_ICONS"); return !(v && *v == '0'); }();
    return on;
}

// --- a PNG of ours: 8-bit RGBA or RGB, not interlaced (scripts/render_button_icons.py: cairo's) ------------------------------
struct Picture {
    int w = 0, h = 0;
    std::vector<std::uint8_t> rgba;
};

std::uint32_t be32(const std::uint8_t *p) { return std::uint32_t(p[0]) << 24 | std::uint32_t(p[1]) << 16 | std::uint32_t(p[2]) << 8 | p[3]; }

bool read_png(const std::string &path, Picture &out) {
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<std::uint8_t> d;
    std::uint8_t buf[65536];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) d.insert(d.end(), buf, buf + n);
    std::fclose(f);
    static const std::uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    if (d.size() < 33 || std::memcmp(d.data(), sig, 8) != 0) return false;
    int w = 0, h = 0, channels = 0;
    std::vector<std::uint8_t> z;
    for (std::size_t p = 8; p + 12 <= d.size();) {
        const std::uint32_t len = be32(&d[p]);
        if (p + 12 + len > d.size()) return false;
        const char *type = reinterpret_cast<const char *>(&d[p + 4]);
        const std::uint8_t *data = &d[p + 8];
        if (!std::memcmp(type, "IHDR", 4)) {
            w = static_cast<int>(be32(data)), h = static_cast<int>(be32(data + 4));
            if (data[8] != 8 || data[12] != 0) return false;           // 8 bits, not interlaced
            channels = data[9] == 6 ? 4 : data[9] == 2 ? 3 : 0;
            if (!channels) return false;
        } else if (!std::memcmp(type, "IDAT", 4)) {
            z.insert(z.end(), data, data + len);
        } else if (!std::memcmp(type, "IEND", 4)) {
            break;
        }
        p += 12 + len;
    }
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    const std::size_t stride = static_cast<std::size_t>(w) * channels;
    std::vector<std::uint8_t> raw((stride + 1) * h);
    uLongf raw_len = static_cast<uLongf>(raw.size());
    if (uncompress(raw.data(), &raw_len, z.data(), static_cast<uLong>(z.size())) != Z_OK || raw_len != raw.size()) return false;
    std::vector<std::uint8_t> cur(stride), prev(stride, 0);
    out.w = w, out.h = h;
    out.rgba.assign(static_cast<std::size_t>(w) * h * 4, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t filter = raw[y * (stride + 1)];
        const std::uint8_t *in = &raw[y * (stride + 1) + 1];
        for (std::size_t i = 0; i < stride; ++i) {
            const int a = i >= static_cast<std::size_t>(channels) ? cur[i - channels] : 0, b = prev[i],
                      c = i >= static_cast<std::size_t>(channels) ? prev[i - channels] : 0;
            int v = in[i];
            switch (filter) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: {
                const int pa = std::abs(b - c), pb = std::abs(a - c), pc = std::abs(a + b - 2 * c);
                v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                break;
            }
            default: break;
            }
            cur[i] = static_cast<std::uint8_t>(v);
        }
        for (int x = 0; x < w; ++x)
            for (int k = 0; k < 4; ++k)
                out.rgba[(static_cast<std::size_t>(y) * w + x) * 4 + k] = k < channels ? cur[x * channels + k] : 255;
        std::swap(cur, prev);
    }
    return true;
}

// --- the glyphs: their boxes in BUTTONSOUT (FRONTEND.md "The BUTTONSOUT font's picture"; inclusive) and their icons ----------
struct Glyph {
    int x0, y0, x1, y1;
    const char *dualsense, *xbox;  // the icon's name in resources/button_icons/<device>/ (nullptr: the game's)
    int action;                    // the key's (ps2::key_name_for), -1: the game's
};
constexpr int kCellW = 26, kCellH = 28, kIcon = 24, kHelpX = 104, kHelpW = 24;  // the font's cells (its glyph table: 26 x 28 each, a 4 x 9 grid)
constexpr Glyph kGlyphs[] = {
    {2, 228, 23, 249, "playstation_button_cross", "xbox_button_color_a_outline", 12},
    {28, 32, 49, 53, "playstation_button_circle", "xbox_button_color_b_outline", 13},
    {2, 200, 23, 221, "playstation_button_square", "xbox_button_color_x_outline", 14},
    {28, 4, 49, 25, "playstation_button_triangle", "xbox_button_color_y_outline", 15},
    {27, 119, 50, 132, "playstation_trigger_l1", "xbox_lb_outline", 16},
    {27, 147, 50, 160, "playstation_trigger_r1", "xbox_rb_outline", 17},
    {29, 61, 48, 80, "playstation_trigger_l2", "xbox_lt_outline", 18},
    {29, 89, 48, 108, "playstation_trigger_r2", "xbox_rt_outline", 19},
    {83, 29, 98, 50, "playstation_button_l3", "xbox_ls_outline", 20},
    {57, 113, 72, 134, "playstation_button_r3", "xbox_rs_outline", 21},
    {2, 6, 23, 22, "playstation5_button_options", "xbox_button_menu_outline", 22},
    {1, 35, 24, 48, "playstation5_button_create", "xbox_button_view_outline", 23},
    // the D-pad's arms point to the pad's centre (the lead): up is the one pointing down
    {5, 89, 20, 108, "playstation_dpad_up", "xbox_dpad_up_outline", 0},
    {4, 117, 19, 136, "playstation_dpad_down", "xbox_dpad_down_outline", 1},
    {3, 146, 22, 161, "playstation_dpad_left", "xbox_dpad_left_outline", 2},
    {2, 174, 21, 189, "playstation_dpad_right", "xbox_dpad_right_outline", 3},
    {53, 85, 74, 110, "playstation_stick_l_up", "xbox_stick_l_up", 0},
    {53, 57, 74, 82, "playstation_stick_l_down", "xbox_stick_l_down", 1},
    {27, 169, 48, 194, "playstation_stick_l_vertical", "xbox_stick_l_vertical", 0},
    {55, 29, 76, 54, "playstation_stick_r_up", "xbox_stick_r_up", 12},
    {55, 1, 76, 26, "playstation_stick_r_down", "xbox_stick_r_down", 14},
    {29, 225, 50, 250, "playstation_stick_r_vertical", "xbox_stick_r_vertical", 12},
    {0, 57, 23, 81, "playstation_stick_r_horizontal", "xbox_stick_r_horizontal", -1},
    {78, 2, 102, 26, "playstation_dpad", "xbox_dpad", -1},
};

// a key's SDL name -> its icon's ("W" -> keyboard_w_outline, "Return" -> keyboard_enter_outline)
std::string key_icon(std::string name) {
    for (char &ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    static const std::map<std::string, std::string> kNames = {
        {"return", "enter"}, {"keypad enter", "numpad_enter"}, {"left shift", "shift"}, {"right shift", "shift"},
        {"left ctrl", "ctrl"}, {"right ctrl", "ctrl"}, {"left alt", "alt"}, {"right alt", "alt"}, {"up", "arrow_up"},
        {"down", "arrow_down"}, {"left", "arrow_left"}, {"right", "arrow_right"}, {"left gui", "win"}, {"right gui", "win"},
        {"`", "tilde"}, {"-", "minus"}, {"=", "equals"}, {"[", "bracket_open"}, {"]", "bracket_close"}, {"\\", "slash_back"},
        {"/", "slash_forward"}, {";", "semicolon"}, {"'", "apostrophe"}, {",", "comma"}, {".", "period"}};
    if (const auto it = kNames.find(name); it != kNames.end()) name = it->second;
    for (char &ch : name) if (ch == ' ') ch = '_';
    return "keyboard_" + name + "_outline";
}

void preload_finals();
std::string icons_folder() {
    static const std::string folder = [] {
        std::vector<std::string> tries;
        if (const char *e = std::getenv("NFS_BUTTON_ICONS_DIR"); e && *e) tries.push_back(e);
        tries.push_back(native::paths::data("button_icons"));          // the installed game's data/
        tries.push_back("../../resources/button_icons");               // the source tree (the run folder tools/ps2-native-recomp)
        for (const std::string &t : tries)
            if (std::FILE *f = std::fopen((t + "/License.txt").c_str(), "rb")) {
                std::fclose(f);
                std::fprintf(stderr, "[icons] the button icons from %s\n", t.c_str());
                return t;
            }
        std::fprintf(stderr, "[icons] no button icons (resources/button_icons): the game's own button pictures\n");
        return std::string();
    }();
    static std::once_flag read_ahead;  // (the finished pictures read while the game boots: preload_finals)
    if (!folder.empty()) std::call_once(read_ahead, preload_finals);
    return folder;
}

// an icon in Kenney's frame (every icon of the pack is drawn in the same square with the same margin, so one size fits all:
// the lead saw "some small, some big" when each was trimmed to what it shows): the frame less its margin (an eighth a side)
const Picture *icon(const std::string &device, const std::string &name) {
    static std::mutex m;
    static std::map<std::string, Picture> cache;
    std::lock_guard lock(m);
    const std::string key = device + "/" + name;
    if (const auto it = cache.find(key); it != cache.end()) return it->second.w ? &it->second : nullptr;
    Picture &p = cache[key];
    Picture full;
    if (icons_folder().empty() || !read_png(icons_folder() + "/" + key + ".png", full)) return nullptr;
    const int mx = full.w / 8, my = full.h / 8;
    p.w = full.w - 2 * mx, p.h = full.h - 2 * my;
    p.rgba.resize(static_cast<std::size_t>(p.w) * p.h * 4);
    for (int y = 0; y < p.h; ++y)
        std::memcpy(&p.rgba[static_cast<std::size_t>(y) * p.w * 4], &full.rgba[(static_cast<std::size_t>(y + my) * full.w + mx) * 4], static_cast<std::size_t>(p.w) * 4);
    return &p;
}

// bilinear sample of a picture at (u, v) in its pixels (straight alpha: colour weighted by alpha)
void sample(const Picture &p, float u, float v, float out[4]) {
    u = std::clamp(u - 0.5f, 0.0f, static_cast<float>(p.w - 1)), v = std::clamp(v - 0.5f, 0.0f, static_cast<float>(p.h - 1));
    const int x0 = static_cast<int>(u), y0 = static_cast<int>(v), x1 = std::min(x0 + 1, p.w - 1), y1 = std::min(y0 + 1, p.h - 1);
    const float fx = u - x0, fy = v - y0;
    float acc[4] = {0, 0, 0, 0};
    const auto add = [&](int x, int y, float wgt) {
        const std::uint8_t *q = &p.rgba[(static_cast<std::size_t>(y) * p.w + x) * 4];
        const float a = q[3] / 255.0f * wgt;
        acc[0] += q[0] * a, acc[1] += q[1] * a, acc[2] += q[2] * a, acc[3] += a;
    };
    add(x0, y0, (1 - fx) * (1 - fy)), add(x1, y0, fx * (1 - fy)), add(x0, y1, (1 - fx) * fy), add(x1, y1, fx * fy);
    out[3] = acc[3];
    for (int k = 0; k < 3; ++k) out[k] = acc[3] > 0 ? acc[k] / acc[3] : 0;
}

// the pad pictures (FRONTB CONTROLLER<n>: their name hashes) and the rows of each the game shows (the rest is GS padding)
struct PadPicture {
    std::uint32_t hash;
    int height;
};
constexpr PadPicture kPadPictures[] = {
    {0x41192184u, 152}, {0x41192185u, 152}, {0x41192186u, 152}, {0x41192187u, 152},                       // 10 - 13 digital
    {0x411921A5u, 152}, {0x411921A6u, 152}, {0x411921A7u, 152}, {0x411921A8u, 152}, {0x411921A9u, 152},  // 20 - 24 analog
    {0x411921C6u, 152}, {0x411921C7u, 152}, {0x411921C8u, 152}, {0x411921C9u, 152}, {0x411921CAu, 152},  // 30 - 34 DualShock 2
};
int pad_picture_height(std::uint32_t hash) {
    for (const PadPicture &p : kPadPictures)
        if (p.hash == hash) return p.height;
    return 0;
}

// a picture's mip levels (2 x 2 boxes, colour by alpha) down to `w0` x `h0`
void add_mips(panel_skins::Swap &s, int w0, int h0) {
    while (s.width.back() > w0 && s.height.back() > h0 && s.width.back() > 1 && s.height.back() > 1) {
        const int pw = s.width.back(), ph = s.height.back(), w = pw / 2, h = ph / 2;
        const std::vector<std::uint8_t> &a = s.sharp.back();
        std::vector<std::uint8_t> b(static_cast<std::size_t>(w) * h * 4);
        each_row(h, [&](int y) {
            for (int x = 0; x < w; ++x) {
                float acc[4] = {0, 0, 0, 0};
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx) {
                        const std::uint8_t *q = &a[(static_cast<std::size_t>(y * 2 + dy) * pw + x * 2 + dx) * 4];
                        const float al = q[3];
                        acc[0] += q[0] * al, acc[1] += q[1] * al, acc[2] += q[2] * al, acc[3] += al;
                    }
                std::uint8_t *q = &b[(static_cast<std::size_t>(y) * w + x) * 4];
                for (int j = 0; j < 3; ++j) q[j] = static_cast<std::uint8_t>(acc[3] > 0 ? std::lround(acc[j] / acc[3]) : 0);
                q[3] = static_cast<std::uint8_t>(std::lround(acc[3] / 4));
            }
        });
        s.width.push_back(w), s.height.push_back(h), s.sharp.push_back(std::move(b));
    }
}

// a pad picture as the device's: its picture fitted (its shape kept, a margin round it) into the rows the game shows, 4 x as large
panel_skins::SwapRef make_pad_picture(const DecodedTexture &image, int shown_height, int device) {
    static std::mutex m;
    static std::map<int, Picture> pictures;
    const Picture *pic = nullptr;
    {
        std::lock_guard lock(m);
        auto [it, fresh] = pictures.try_emplace(device);
        if (fresh) read_png(icons_folder() + "/pictures/" + (device == 2 ? "dualsense" : device == 1 ? "xbox" : "keyboard") + ".png", it->second);
        if (it->second.w) pic = &it->second;
    }
    if (!pic) return nullptr;
    constexpr int kPicScale = 4;
    const int W = image.width * kPicScale, H = image.height * kPicScale, bh = std::min(shown_height, image.height) * kPicScale;
    std::vector<std::uint8_t> out(static_cast<std::size_t>(W) * H * 4, 0);
    const float margin = 0.08f, bw = W * (1 - 2 * margin), bhh = bh * (1 - 2 * margin);
    const float k = std::min(bw / pic->w, bhh / pic->h), iw = pic->w * k, ih = pic->h * k, ox = (W - iw) / 2, oy = (bh - ih) / 2;
    for (int y = std::max(0, static_cast<int>(oy)); y < std::min(H, static_cast<int>(std::ceil(oy + ih))); ++y)
        for (int x = std::max(0, static_cast<int>(ox)); x < std::min(W, static_cast<int>(std::ceil(ox + iw))); ++x) {
            float c[4];
            sample(*pic, (x + 0.5f - ox) / k, (y + 0.5f - oy) / k, c);
            if (c[3] <= 0) continue;
            std::uint8_t *q = &out[(static_cast<std::size_t>(y) * W + x) * 4];
            for (int j = 0; j < 3; ++j) q[j] = static_cast<std::uint8_t>(std::lround(c[j]));
            q[3] = static_cast<std::uint8_t>(std::lround(std::min(1.0f, c[3]) * 255.0f));
        }
    auto s = std::make_shared<panel_skins::Swap>();
    s->scale = kPicScale;
    s->width.push_back(W), s->height.push_back(H), s->sharp.push_back(std::move(out));
    add_mips(*s, image.width, image.height);
    std::fprintf(stderr, "[icons] the Controller page's picture for the %s: %d x %d\n", device == 2 ? "DualSense" : device == 1 ? "Xbox pad" : "keyboard", W, H);
    return s;
}

struct Made {
    std::uint32_t variant = 0;
    panel_skins::SwapRef swap;
};

// (2026-12-25, the lead: "it should be saved as files and free to ship because we made it") the icons' layer of a picture - ours
// alone: Kenney's icons (CC0) in the font's cells, the rest clear - and the cells it covers, made once and kept as a file
// (button_icons/made/<name>.bin: "NFBI", w, h, the cells, the RGBA zlib'd). The game's own glyphs (the wheel, ...) are not in
// it: they come from the game's picture at each start, the only work left there
struct Layer {
    int w = 0, h = 0;
    std::vector<std::array<int, 3>> cells;  // (x, y, width) in the game's texels, kCellH tall
    std::vector<std::uint8_t> rgba;
};
constexpr std::uint32_t kLayerMagic = 0x4942464Eu;  // "NFBI"
bool read_layer(const std::string &path, Layer &l) {
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<std::uint8_t> d;
    std::uint8_t buf[65536];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) d.insert(d.end(), buf, buf + n);
    std::fclose(f);
    const auto u32 = [&](std::size_t at) { std::uint32_t v = 0; if (at + 4 <= d.size()) std::memcpy(&v, &d[at], 4); return v; };
    if (d.size() < 16 || u32(0) != kLayerMagic) return false;
    l.w = static_cast<int>(u32(4)), l.h = static_cast<int>(u32(8));
    const std::uint32_t n = u32(12);
    std::size_t at = 16;
    if (n > 256 || at + n * 12u > d.size()) return false;
    l.cells.resize(n);
    for (std::uint32_t i = 0; i < n; ++i, at += 12) l.cells[i] = {static_cast<int>(u32(at)), static_cast<int>(u32(at + 4)), static_cast<int>(u32(at + 8))};
    l.rgba.resize(static_cast<std::size_t>(l.w) * l.h * 4);
    uLongf len = static_cast<uLongf>(l.rgba.size());
    return uncompress(l.rgba.data(), &len, d.data() + at, static_cast<uLong>(d.size() - at)) == Z_OK && len == l.rgba.size();
}
bool write_layer(const std::string &path, const Layer &l) {
    std::vector<std::uint8_t> z(compressBound(static_cast<uLong>(l.rgba.size())));
    uLongf zn = static_cast<uLongf>(z.size());
    if (compress2(z.data(), &zn, l.rgba.data(), static_cast<uLong>(l.rgba.size()), 6) != Z_OK) return false;
    const std::string part = path + ".part";
    std::FILE *f = std::fopen(part.c_str(), "wb");
    if (!f) return false;
    const std::uint32_t head[4] = {kLayerMagic, static_cast<std::uint32_t>(l.w), static_cast<std::uint32_t>(l.h), static_cast<std::uint32_t>(l.cells.size())};
    bool ok = std::fwrite(head, 4, 4, f) == 4;
    for (const auto &c : l.cells) {
        const std::uint32_t v[3] = {static_cast<std::uint32_t>(c[0]), static_cast<std::uint32_t>(c[1]), static_cast<std::uint32_t>(c[2])};
        ok = ok && std::fwrite(v, 4, 3, f) == 3;
    }
    ok = ok && std::fwrite(z.data(), 1, zn, f) == zn;
    ok = std::fclose(f) == 0 && ok;
    return ok && std::rename(part.c_str(), path.c_str()) == 0;
}
// the layer's name: the device's, the keyboard's by the keys it shows (keys.ini: a layout of its own, a file of its own)
std::string layer_name(int device, bool race) {
    if (device == 2) return "dualsense";
    if (device == 1) return "xbox";
    std::uint32_t hsh = 2166136261u;  // FNV-1a over the keys' names
    for (const Glyph &g : kGlyphs)
        for (const char ch : (g.action < 0 ? std::string() : ps2::key_name_for(g.action, race)) + "|") hsh = (hsh ^ static_cast<std::uint8_t>(ch)) * 16777619u;
    for (const char ch : ps2::key_name_for(kGlyphs[1].action, false)) hsh = (hsh ^ static_cast<std::uint8_t>(ch)) * 16777619u;
    char name[40];
    std::snprintf(name, sizeof name, "keyboard_%08x", hsh);
    return name;
}
// the layer made from the icons (the slow part: each icon read and fitted into its cell)
Layer build_layer(int W, int H, int device, bool race) {
    Layer l;
    l.w = W, l.h = H;
    l.rgba.assign(static_cast<std::size_t>(W) * H * 4, 0);
    const auto put = [&](const Picture &ic, int cx, int cy, int cw) {
        l.cells.push_back({cx, cy, cw});
        const int side = std::min(kIcon, cw - 2);
        const int bx0 = (cx + (cw - side) / 2) * kScale, by0 = (cy + (kCellH - side) / 2) * kScale;
        const float bw = static_cast<float>(side * kScale), bh = bw;
        const float k = std::min(bw / ic.w, bh / ic.h);
        const float iw = ic.w * k, ih = ic.h * k, ox = bx0 + (bw - iw) / 2, oy = by0 + (bh - ih) / 2;
        for (int y = static_cast<int>(oy); y < static_cast<int>(std::ceil(oy + ih)) && y < H; ++y)
            for (int x = static_cast<int>(ox); x < static_cast<int>(std::ceil(ox + iw)) && x < W; ++x) {
                float c[4];
                sample(ic, (x + 0.5f - ox) / k, (y + 0.5f - oy) / k, c);
                if (c[3] <= 0) continue;
                std::uint8_t *q = &l.rgba[(static_cast<std::size_t>(y) * W + x) * 4];
                for (int j = 0; j < 3; ++j) q[j] = static_cast<std::uint8_t>(std::lround(c[j]));
                q[3] = static_cast<std::uint8_t>(std::lround(std::min(1.0f, c[3]) * 255.0f));
            }
    };
    const auto icon_for = [&](const Glyph &g, bool keys_race) -> const Picture * {
        if (device == 2) return icon("dualsense", g.dualsense);
        if (device == 1) return icon("xbox", g.xbox);
        if (g.action < 0) return nullptr;
        const std::string key = ps2::key_name_for(g.action, keys_race);
        return key.empty() ? nullptr : icon("keyboard", key_icon(key));
    };
    // (the glyph's cell: the font's 26 x 28, the game draws the whole cell - every icon the same size, the lead: "some
    // small, some big" when each was fitted to the game's drawing; the font table read 2026-12-24, FRONTEND.md)
    for (const Glyph &g : kGlyphs)
        if (const Picture *ic = icon_for(g, race)) put(*ic, g.x0 / kCellW * kCellW, g.y0 / kCellH * kCellH, kCellW);
    // the menus' Help glyph (Circle with the menus' key) in the picture's free strip (x 104..127, y 0..27): the Controller
    // configuration screens' "Help" hint is drawn from it (hud_layout.cpp, help_glyph) - their list shows the race's keys,
    // and Circle is the horn there (the lead: "why is hint E anyways? I made it H right?")
    if (const Picture *ic = icon_for(kGlyphs[1], false)) put(*ic, kHelpX, 0, kHelpW);
    return l;
}
// the layer: from the shipped file, else made now and kept (the source tree's / the installed game's button_icons/made)
std::shared_ptr<const Layer> layer_for(int W, int H, int device, bool race) {
    static std::mutex m;
    static std::map<std::string, std::shared_ptr<const Layer>> layers;
    const std::string name = layer_name(device, race);
    std::lock_guard lock(m);
    if (const auto it = layers.find(name); it != layers.end()) return it->second;
    auto l = std::make_shared<Layer>();
    const std::string path = icons_folder() + "/made/" + name + ".bin";
    if (!(read_layer(path, *l) && l->w == W && l->h == H)) {
        *l = build_layer(W, H, device, race);
        std::error_code ec;
        std::filesystem::create_directories(icons_folder() + "/made", ec);
        std::fprintf(stderr, "[icons] the %s layer made from the icons and %s %s\n", name.c_str(), write_layer(path, *l) ? "kept as" : "NOT kept (no room to write):", path.c_str());
    }
    layers[name] = l;
    return l;
}

// (2026-12-25) the finished pictures - the layer with the game's own glyphs enlarged in, every mip level - kept as files too
// (button_icons/made/cache/<name>.pic: "NFBP", the game picture's hash, the levels, the RGBA zlib'd) and read by a thread of
// their own while the game boots (icons_folder starts it): the main menu's first picture finds them made (it was 70 - 360 ms
// of the render thread waiting at Start, the sound running dry). Not shipped: the game's glyphs are in them; made at the first run
constexpr std::uint32_t kFinalMagic = 0x5042464Eu;  // "NFBP"
struct Final {
    std::uint32_t hash = 0;
    panel_skins::SwapRef swap;
};
std::mutex g_finals_m;
std::map<std::string, Final> g_finals;
std::uint32_t picture_hash(const DecodedTexture &image) {
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < image.rgba.size(); i += 4) {
        std::uint32_t v;
        std::memcpy(&v, &image.rgba[i], 4);
        h = (h ^ v) * 16777619u;
    }
    return h ^ static_cast<std::uint32_t>(image.width << 16 | image.height);
}
std::string finals_folder() { return icons_folder() + "/made/cache"; }
void save_final(const std::string &name, std::uint32_t hash, panel_skins::SwapRef swap) {
    std::thread([name, hash, swap] {
        std::vector<std::uint8_t> raw;
        for (const auto &level : swap->sharp) raw.insert(raw.end(), level.begin(), level.end());
        std::vector<std::uint8_t> z(compressBound(static_cast<uLong>(raw.size())));
        uLongf zn = static_cast<uLongf>(z.size());
        if (compress2(z.data(), &zn, raw.data(), static_cast<uLong>(raw.size()), 1) != Z_OK) return;
        std::error_code ec;
        std::filesystem::create_directories(finals_folder(), ec);
        const std::string path = finals_folder() + "/" + name + ".pic", part = path + ".part";
        std::FILE *f = std::fopen(part.c_str(), "wb");
        if (!f) return;
        std::vector<std::uint32_t> head = {kFinalMagic, hash, static_cast<std::uint32_t>(swap->scale), static_cast<std::uint32_t>(swap->sharp.size())};
        for (std::size_t i = 0; i < swap->sharp.size(); ++i) head.push_back(static_cast<std::uint32_t>(swap->width[i])), head.push_back(static_cast<std::uint32_t>(swap->height[i]));
        bool ok = std::fwrite(head.data(), 4, head.size(), f) == head.size() && std::fwrite(z.data(), 1, zn, f) == zn;
        ok = std::fclose(f) == 0 && ok;
        if (ok && std::rename(part.c_str(), path.c_str()) == 0) std::fprintf(stderr, "[icons] the finished %s picture kept as %s\n", name.c_str(), path.c_str());
    }).detach();
}
bool load_final(const std::string &path, std::string &name, Final &out) {
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<std::uint8_t> d;
    std::uint8_t buf[65536];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) d.insert(d.end(), buf, buf + n);
    std::fclose(f);
    const auto u32 = [&](std::size_t at) { std::uint32_t v = 0; if (at + 4 <= d.size()) std::memcpy(&v, &d[at], 4); return v; };
    if (d.size() < 16 || u32(0) != kFinalMagic) return false;
    const std::uint32_t levels = u32(12);
    if (levels == 0 || levels > 16 || d.size() < 16 + levels * 8u) return false;
    auto s = std::make_shared<panel_skins::Swap>();
    s->scale = static_cast<int>(u32(8));
    std::size_t total = 0;
    for (std::uint32_t i = 0; i < levels; ++i) {
        s->width.push_back(static_cast<int>(u32(16 + i * 8))), s->height.push_back(static_cast<int>(u32(20 + i * 8)));
        total += static_cast<std::size_t>(s->width.back()) * s->height.back() * 4;
    }
    std::vector<std::uint8_t> raw(total);
    uLongf len = static_cast<uLongf>(total);
    const std::size_t at = 16 + levels * 8u;
    if (uncompress(raw.data(), &len, d.data() + at, static_cast<uLong>(d.size() - at)) != Z_OK || len != total) return false;
    std::size_t from = 0;
    for (std::uint32_t i = 0; i < levels; ++i) {
        const std::size_t n = static_cast<std::size_t>(s->width[i]) * s->height[i] * 4;
        s->sharp.emplace_back(raw.begin() + static_cast<std::ptrdiff_t>(from), raw.begin() + static_cast<std::ptrdiff_t>(from + n));
        from += n;
    }
    name = std::filesystem::path(path).stem().string();
    out.hash = u32(4), out.swap = std::move(s);
    return true;
}
void preload_finals() {
    std::thread([] {
        const auto started = std::chrono::steady_clock::now();
        std::error_code ec;
        int n = 0;
        for (const auto &e : std::filesystem::directory_iterator(finals_folder(), ec)) {
            if (e.path().extension() != ".pic") continue;
            std::string name;
            Final f;
            if (!load_final(e.path().string(), name, f)) continue;
            std::lock_guard lock(g_finals_m);
            g_finals.try_emplace(name, std::move(f)), ++n;
        }
        if (n) std::fprintf(stderr, "[icons] %d finished button pictures read ahead in %.1f ms\n", n, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    }).detach();
}

panel_skins::SwapRef make(const DecodedTexture &image, int device) {
    const auto started = std::chrono::steady_clock::now();
    const int W = image.width * kScale, H = image.height * kScale;
    const bool race = race_keys();
    const std::string name = layer_name(device, race);
    const std::uint32_t hash = picture_hash(image);
    {
        std::lock_guard lock(g_finals_m);
        if (const auto it = g_finals.find(name); it != g_finals.end() && it->second.hash == hash && it->second.swap) return it->second.swap;
    }
    const std::shared_ptr<const Layer> layer = layer_for(W, H, device, race);
    if (layer->cells.empty()) return nullptr;
    // which of the game's texels a cell of the layer covers (those are the layer's; the rest the game's picture, enlarged)
    std::vector<std::uint8_t> covered(static_cast<std::size_t>(image.width) * image.height, 0);
    for (const auto &c : layer->cells)
        for (int y = std::max(0, c[1]); y < std::min(image.height, c[1] + kCellH); ++y)
            for (int x = std::max(0, c[0]); x < std::min(image.width, c[0] + c[2]); ++x) covered[static_cast<std::size_t>(y) * image.width + x] = 1;
    Picture game{image.width, image.height, image.rgba};
    std::vector<std::uint8_t> out(static_cast<std::size_t>(W) * H * 4);
    each_row(H, [&](int y) {
        const std::size_t row = static_cast<std::size_t>(y) * W * 4;
        const int gy = y / kScale;
        for (int x = 0; x < W; ++x) {
            std::uint8_t *q = &out[row + static_cast<std::size_t>(x) * 4];
            if (covered[static_cast<std::size_t>(gy) * image.width + x / kScale]) {
                std::memcpy(q, &layer->rgba[row + static_cast<std::size_t>(x) * 4], 4);
                continue;
            }
            float c[4];
            sample(game, (x + 0.5f) / kScale, (y + 0.5f) / kScale, c);
            for (int k = 0; k < 3; ++k) q[k] = static_cast<std::uint8_t>(std::lround(c[k]));
            q[3] = static_cast<std::uint8_t>(std::lround(c[3] * 255.0f));
        }
    });
    auto s = std::make_shared<panel_skins::Swap>();
    s->scale = kScale;
    s->width.push_back(W), s->height.push_back(H), s->sharp.push_back(std::move(out));
    add_mips(*s, image.width, image.height);  // (its mip levels, colour by alpha, down to the game's own size)
    std::fprintf(stderr, "[icons] the button picture for the %s: %zu glyphs, %d x %d, made in %.1f ms\n", device == 2 ? "DualSense" : device == 1 ? "Xbox pad" : "keyboard",
                 layer->cells.size(), W, H, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    {
        std::lock_guard lock(g_finals_m);
        g_finals[name] = {hash, s};
    }
    save_final(name, hash, s);
    return s;
}

}  // namespace

// (2026-12-24, the lead: a 0.3 s stutter at every switch) the picture's name: the device, the keyboard's layout (driving) and the
// keys file's reading - a picture once made is found again (here and in the renderer's GPU copies) instead of made anew
// the keyboard's keys of the race layout: while driving, and on the Controller pages' configuration screens (the lead's R1 of
// "Joystick Config Port1": its list is the race's controls - Accelerate showed the menus' Enter)
bool race_keys() {
    if (ps2::driving()) return true;
    const std::uint32_t menu = ps2::ld32(game::CurrentMenuSystem), node = menu ? ps2::ld32(menu + 0x19Cu) : 0u;
    const std::uint32_t config = node ? ps2::ld32(node + 0x10u) : 0u, name = config ? ps2::ld32(config + 0x08u) : 0u;
    static const char kWant[] = "Joystick Config";
    if (!name) return false;
    for (std::uint32_t i = 0; i + 1 < sizeof kWant; ++i)
        if (ps2::ld8(name + i) != static_cast<std::uint8_t>(kWant[i])) return false;
    return true;
}

constexpr std::uint32_t kHelpGlyph = native::modern_memory::kScratch + 0xA40u;  // our tTTGlyph (0x20; position_zero's at +0xA00)

HelpSwap help_glyph(std::uint32_t chunk) {
    HelpSwap swap;
    if (chunk && ps2::ld32(chunk + 0x50u) == kButtonsOut && native::modern_mode::on() && !ps2::driving()) {
        char name[25] = {};
        for (std::uint32_t i = 0; i < 24; ++i) name[i] = static_cast<char>(ps2::ld8(chunk + 0x10u + i));
        if (!std::strcmp(name, "THROTTLE_ALTERNATE_BUTT") || !std::strcmp(name, "BRAKE_ALTERNATE_BUTTON")) {
            if (!race_keys()) return swap;
            const std::uint32_t y = ps2::ld32(chunk + 0x34u);
            float top;
            std::memcpy(&top, &y, 4);
            top -= 2.0f;
            std::uint32_t bits;
            std::memcpy(&bits, &top, 4);
            swap.moved = chunk, swap.old_y = y;
            ps2::st32(chunk + 0x34u, bits), ps2::st8(chunk + 0x2Bu, 7);
            return swap;
        }
    }
    // FlailerTextChunk: TopLeftY +0x34, FontHash +0x50, String +0x64; the hint lies at y 427 (the list's glyphs above 330)
    if (!chunk || ps2::ld32(chunk + 0x50u) != kButtonsOut || ps2::ld8(chunk + 0x64u) != 'k' || ps2::ld8(chunk + 0x65u) != 0) return swap;
    const std::uint32_t y = ps2::ld32(chunk + 0x34u);
    float top;
    std::memcpy(&top, &y, 4);
    if (top < 380.0f || !native::modern_mode::on() || ps2::driving() || !race_keys()) return swap;
    std::uint32_t font = 0;
    int guard = 0;
    for (std::uint32_t f = ps2::ld32(game::Font_LoadedFonts); f && f != game::Font_LoadedFonts && guard < 64; f = ps2::ld32(f), ++guard)
        if (const std::uint32_t header = ps2::ld32(f + 0x408u); header && ps2::ld32(header + 0x8u) == kButtonsOut) font = f;
    const std::uint32_t slot = font ? font + 0x8u + 'k' * 4u : 0u, k = slot ? ps2::ld32(slot) : 0u;
    if (!k) return swap;
    for (std::uint32_t i = 0; i < 0x20u; i += 4) ps2::st32(kHelpGlyph + i, ps2::ld32(k + i));  // k's glyph (its advance, offset)
    const float x = static_cast<float>(kHelpX), w = static_cast<float>(kHelpW);
    std::uint32_t bits;
    std::memcpy(&bits, &x, 4), ps2::st32(kHelpGlyph + 0x4u, bits), ps2::st32(kHelpGlyph + 0x8u, 0u);  // mPosX, mPosY 0
    std::memcpy(&bits, &w, 4), ps2::st32(kHelpGlyph + 0xCu, bits);                                      // mWidth
    ps2::st16(kHelpGlyph + 0x2u, 0), ps2::st32(kHelpGlyph + 0x1Cu, 0u);                                  // no kerning
    swap.slot = slot, swap.old = k;
    ps2::st32(slot, kHelpGlyph);
    ps2::st8(chunk + 0x2Bu, 7);  // DirtyFlag: its strip laid out again now (the game keeps a text's glyphs until it changes)
    return swap;
}

void help_glyph_end(const HelpSwap &swap) {
    if (swap.slot) ps2::st32(swap.slot, swap.old);
    if (swap.moved) ps2::st32(swap.moved + 0x34u, swap.old_y);
}

bool swapped(std::uint32_t name_hash) { return name_hash == kButtonsOut || pad_picture_height(name_hash) > 0; }

std::uint32_t variant() {
    if (!wanted()) return 0;
    const int device = ps2::input_device();
    // (a pad's picture needs no keys: the keys file read again - the window's focus back - leaves it as it is)
    return static_cast<std::uint32_t>(device + 1) | (device == 0 ? (race_keys() ? 8u : 0u) | ps2::input_generation() << 4 : 0u);
}

panel_skins::SwapRef find(const DecodedTexture &image) {
    if (image.rgba.empty() || !wanted() || icons_folder().empty()) return nullptr;
    if (const int shown = pad_picture_height(image.name_hash)) {  // (a Controller page's pad picture)
        static std::mutex pm;
        static std::map<std::pair<std::uint32_t, int>, panel_skins::SwapRef> pads;
        const int device = ps2::input_device();
        std::lock_guard lock(pm);
        panel_skins::SwapRef &e = pads[{image.name_hash, device}];
        if (!e) e = make_pad_picture(image, shown, device);
        return e;
    }
    if (image.name_hash != kButtonsOut) return nullptr;
    static std::mutex m;
    static std::map<std::uint32_t, Made> made;  // (by variant: the pads' two, the keyboard's two layouts, a keys.ini read or two)
    // the pads' pictures made at once beside the first (they need no keys): the first switch to a pad finds its picture ready
    static std::once_flag ahead;
    std::call_once(ahead, [&image] {
        std::thread([copy = image, now = ps2::input_device()] {
            for (const int device : {now == 1 ? 2 : 1, now == 1 ? 1 : 2}) {  // (the device in use last: it is being made right now beside this)
                if (device == now) break;
                {
                    std::lock_guard lock(m);
                    if (const auto it = made.find(static_cast<std::uint32_t>(device + 1)); it != made.end() && it->second.swap) continue;
                }
                panel_skins::SwapRef s = make(copy, device);
                std::lock_guard lock(m);
                Made &e = made[static_cast<std::uint32_t>(device + 1)];
                if (!e.swap) e.swap = std::move(s);
            }
        }).detach();
    });
    const std::uint32_t v = variant();
    {
        std::lock_guard lock(m);
        if (const auto it = made.find(v); it != made.end() && it->second.swap) return it->second.swap;
    }
    panel_skins::SwapRef s = make(image, ps2::input_device());  // (outside the lock: the pads' made beside it meanwhile)
    std::lock_guard lock(m);
    Made &e = made[v];
    if (!e.swap) e.swap = std::move(s);
    const panel_skins::SwapRef swap = e.swap;
    while (made.size() > 12) made.erase(made.begin()->first == v ? std::next(made.begin()) : made.begin());
    return swap;
}

}  // namespace native::button_icons
