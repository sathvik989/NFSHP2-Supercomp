// (2026-12-22, split screen: "10th" shown as "1th") The race position's big digits (the HUD's BIGRACE_POSITION, font 207AB84A,
// texture FONT_POSITION: 106 texels a cell, orange italic with a black outline) have 1..9 only: the game never shows more
// than 8th. With Modern's 16 racers a 10th place lost its 0. The 0 is made here from the HUD font's own 0 (texture FONT_HUD:
// the font of the "/10" beside the position, the same italic face; the lead: "get the one next to the blue one, the /10
// one", "enlarge and upscale"): its white shape (outline left off) enlarged so it is exactly as tall as the 8's white
// shape, smoothed (bicubic, then a small blur, at 8 x the size) and cut at half, then a fresh black outline as thick as
// the big digits' own (2 texels: enlarging the small 0's own outline made it twice theirs, the lead's "extra black
// stroke"), averaged down; its ink then as tall as the 8's (66 texels) and about as wide (60 / 61). The lead chose this
// one from pictures made offline the same way (scratchpad zero_size.png, 2026-12-22).
// It lies on a page of its own below the big font's texture (its glyph's mPosY past the texture's height), so the game's
// own text code lays it out and compose.cpp draws such a quad from this page. Built from the loaded game textures: nothing
// of the game is kept in the port. Modern mode only (the glyph is set only there).

#include "position_zero.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "texture_decode.hpp"

#include "ps2/memory.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace native::position_zero {

namespace {

constexpr std::uint32_t kBigFont = 0x207AB84Au;                             // the big digits' font (tTTFontHeader mHashID)
constexpr std::uint32_t kGlyph = native::modern_memory::kScratch + 0xA00u;  // our tTTGlyph (0x20, the reserve; event_letters' end at +0x9C0)
constexpr int kSuper = 8;                                                    // samples a texel while the 0 is made
constexpr float kBlur = 1.2f;                                                // the smoothing (texels, a Gaussian's sigma)

float rdf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }
void wrf(std::uint32_t a, float v) { std::uint32_t w; std::memcpy(&w, &v, 4); ps2::st32(a, w); }

constexpr std::uint32_t string_hash(const char *s) {  // bStringHash
    std::uint32_t h = 0xFFFFFFFFu;
    for (; *s; ++s) h = h * 33u + static_cast<std::uint8_t>(*s);
    return h;
}
constexpr std::uint32_t kHudTexture = string_hash("FONT_HUD");  // the "/10"'s font, by its texture's name

std::uint32_t find_font(bool by_texture, std::uint32_t hash) {
    int guard = 0;
    for (std::uint32_t f = ps2::ld32(game::Font_LoadedFonts); f && f != game::Font_LoadedFonts && guard < 64; f = ps2::ld32(f), ++guard) {
        const std::uint32_t header = ps2::ld32(f + 0x408u), info = ps2::ld32(f + 0x414u);
        if (by_texture ? info && guest::TextureInfo{info}.NameHash() == hash : header && ps2::ld32(header + 0x8u) == hash) return f;
    }
    return 0;
}

// a glyph of a decoded font texture: its texels, its fill grey (the brightest), how much fill (white inside, not outline) each holds
struct Letter {
    const DecodedTexture *t = nullptr;
    int x = 0, y = 0, w = 0, h = 0, grey = 1;
    Letter(const DecodedTexture &tex, std::uint32_t g) : t(&tex) {
        x = static_cast<int>(rdf(g + 4u)), y = static_cast<int>(rdf(g + 8u)), w = static_cast<int>(rdf(g + 0xCu)), h = static_cast<int>(rdf(g + 0x10u));
        for (int j = 0; j < h; ++j)
            for (int i = 0; i < w; ++i)
                if (const std::uint8_t *p = at(i, j); p && p[3] > 200 && p[0] > grey) grey = p[0];
    }
    const std::uint8_t *at(int i, int j) const {
        if (i < 0 || j < 0 || i >= w || j >= h || x + i >= t->width || y + j >= t->height) return nullptr;
        return &t->rgba[(static_cast<std::size_t>(y + j) * t->width + (x + i)) * 4];
    }
    float fill(int i, int j) const {
        const std::uint8_t *p = at(i, j);
        return p ? std::min(1.0f, static_cast<float>(p[0]) / static_cast<float>(grey)) * (static_cast<float>(p[3]) / 255.0f) : 0.0f;
    }
};

struct Made {
    std::uint32_t big_info = 0, big_image = 0;
    std::shared_ptr<const DecodedTexture> page;
    float w = 0, h = 0, advance = 0, offset = 0;
};
Made g_made;

// Catmull-Rom weights for the 4 taps round t (0..1)
std::array<float, 4> cubic(float t) {
    const float t2 = t * t, t3 = t2 * t;
    return {0.5f * (-t3 + 2 * t2 - t), 0.5f * (3 * t3 - 5 * t2 + 2), 0.5f * (-3 * t3 + 4 * t2 + t), 0.5f * (t3 - t2)};
}

// a separable Gaussian over a w x h field
void gaussian(std::vector<float> &f, int w, int h, float sigma) {
    const int r = static_cast<int>(std::ceil(3.0f * sigma));
    std::vector<float> k(static_cast<std::size_t>(2 * r + 1));
    float sum = 0;
    for (int d = -r; d <= r; ++d) sum += k[static_cast<std::size_t>(d + r)] = std::exp(-0.5f * static_cast<float>(d * d) / (sigma * sigma));
    for (float &v : k) v /= sum;
    std::vector<float> g(f.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float v = 0;
            for (int d = -r; d <= r; ++d) v += k[static_cast<std::size_t>(d + r)] * f[static_cast<std::size_t>(y) * w + std::clamp(x + d, 0, w - 1)];
            g[static_cast<std::size_t>(y) * w + x] = v;
        }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float v = 0;
            for (int d = -r; d <= r; ++d) v += k[static_cast<std::size_t>(d + r)] * g[static_cast<std::size_t>(std::clamp(y + d, 0, h - 1)) * w + x];
            f[static_cast<std::size_t>(y) * w + x] = v;
        }
}

bool make(std::uint32_t big, std::uint32_t hud) {
    const std::uint32_t big_info = ps2::ld32(big + 0x414u), hud_info = ps2::ld32(hud + 0x414u);
    const std::uint32_t eight = ps2::ld32(big + 0x8u + '8' * 4u), zero = ps2::ld32(hud + 0x8u + '0' * 4u);
    if (!big_info || !hud_info || !eight || !zero) return false;
    const guest::TextureInfo bi{big_info};
    if (g_made.page && g_made.big_info == big_info && g_made.big_image == bi.ImageData()) return true;
    DecodedTexture bt, ht;
    if (!decode_texture(bi, bt) || !decode_texture(guest::TextureInfo{hud_info}, ht) || bt.width <= 0 || ht.width <= 0) return false;
    const Letter e(bt, eight), z(ht, zero);
    // the 8: its ink's box (alpha over 20) and its fill's rows; the outline is what lies between
    int ix0 = e.w, ix1 = 0, iy0 = e.h, iy1 = 0, fy0 = e.h, fy1 = 0;
    for (int j = 0; j < e.h; ++j)
        for (int i = 0; i < e.w; ++i)
            if (const std::uint8_t *p = e.at(i, j); p && p[3] > 20) {
                ix0 = std::min(ix0, i), ix1 = std::max(ix1, i + 1), iy0 = std::min(iy0, j), iy1 = std::max(iy1, j + 1);
                if (p[3] > 128 && p[0] * 2 > e.grey) fy0 = std::min(fy0, j), fy1 = std::max(fy1, j + 1);
            }
    // the small 0's white shape (fill over half), with a texel round it
    int zx0 = z.w, zx1 = 0, zy0 = z.h, zy1 = 0;
    for (int j = 0; j < z.h; ++j)
        for (int i = 0; i < z.w; ++i)
            if (z.fill(i, j) > 0.5f) zx0 = std::min(zx0, i), zx1 = std::max(zx1, i + 1), zy0 = std::min(zy0, j), zy1 = std::max(zy1, j + 1);
    if (ix1 <= ix0 || fy1 <= fy0 || zx1 <= zx0 || zy1 <= zy0) return false;
    const int ink_h = iy1 - iy0, fill_h = fy1 - fy0;
    const float outline = 0.5f * static_cast<float>(ink_h - fill_h);
    const float k = static_cast<float>(fill_h) / static_cast<float>(zy1 - zy0);  // texels of the big 0 a texel of the small one
    const int sx0 = zx0 - 1, sy0 = zy0 - 1, sw = zx1 - zx0 + 2, sh = zy1 - zy0 + 2;  // the small shape with its texel round it
    // enlarged (bicubic) to kSuper samples a big texel, a border for the outline round it
    const int pad = static_cast<int>(std::lround(outline * kSuper)) + kSuper;
    const int fw = static_cast<int>(std::lround(static_cast<float>(sw) * k * kSuper)), fh = static_cast<int>(std::lround(static_cast<float>(sh) * k * kSuper));
    const int W = fw + 2 * pad, H = fh + 2 * pad;
    std::vector<float> f(static_cast<std::size_t>(W) * H, 0.0f);
    for (int Y = 0; Y < fh; ++Y) {
        const float sy = (static_cast<float>(Y) + 0.5f) * static_cast<float>(sh) / static_cast<float>(fh) - 0.5f;
        const int y0 = static_cast<int>(std::floor(sy));
        const auto wy = cubic(sy - static_cast<float>(y0));
        for (int X = 0; X < fw; ++X) {
            const float sx = (static_cast<float>(X) + 0.5f) * static_cast<float>(sw) / static_cast<float>(fw) - 0.5f;
            const int x0 = static_cast<int>(std::floor(sx));
            const auto wx = cubic(sx - static_cast<float>(x0));
            float v = 0;
            for (int j = 0; j < 4; ++j)
                for (int i = 0; i < 4; ++i) {
                    const int u = std::clamp(x0 - 1 + i, 0, sw - 1), t = std::clamp(y0 - 1 + j, 0, sh - 1);
                    v += wx[static_cast<std::size_t>(i)] * wy[static_cast<std::size_t>(j)] * z.fill(sx0 + u, sy0 + t);
                }
            f[static_cast<std::size_t>(Y + pad) * W + (X + pad)] = std::clamp(v, 0.0f, 1.0f);
        }
    }
    gaussian(f, W, H, kBlur * kSuper);
    // cut at half; the outline: the shape grown by the big digits' outline (a square of samples round each, as the picture made)
    std::vector<std::uint8_t> in(f.size()), out(f.size(), 0), rows(f.size(), 0);
    for (std::size_t i = 0; i < f.size(); ++i) in[i] = f[i] > 0.5f;
    const int r = static_cast<int>(std::lround(outline * kSuper));
    for (int Y = 0; Y < H; ++Y)  // (across, then down: a square)
        for (int X = 0; X < W; ++X) {
            bool any = false;
            for (int d = -r; d <= r && !any; ++d) any = X + d >= 0 && X + d < W && in[static_cast<std::size_t>(Y) * W + (X + d)];
            rows[static_cast<std::size_t>(Y) * W + X] = any;
        }
    for (int Y = 0; Y < H; ++Y)
        for (int X = 0; X < W; ++X) {
            bool any = false;
            for (int d = -r; d <= r && !any; ++d) any = Y + d >= 0 && Y + d < H && rows[static_cast<std::size_t>(Y + d) * W + X];
            out[static_cast<std::size_t>(Y) * W + X] = any;
        }
    // averaged down: alpha the outline's cover, grey the white shape's share of it (the 8's fill grey)
    const int cw = W / kSuper, ch = H / kSuper;
    std::vector<std::uint8_t> cell(static_cast<std::size_t>(cw) * ch * 4, 0);
    int c0 = cw, c1 = 0, r0 = ch, r1 = 0;  // its ink (alpha >= half)
    for (int y = 0; y < ch; ++y)
        for (int x = 0; x < cw; ++x) {
            int a = 0, o = 0;
            for (int b = 0; b < kSuper; ++b)
                for (int c = 0; c < kSuper; ++c) {
                    const std::size_t i = static_cast<std::size_t>(y * kSuper + b) * W + (x * kSuper + c);
                    a += in[i], o += out[i];
                }
            if (!o) continue;
            std::uint8_t *p = &cell[(static_cast<std::size_t>(y) * cw + x) * 4];
            p[0] = p[1] = p[2] = static_cast<std::uint8_t>(std::lround(static_cast<float>(e.grey) * static_cast<float>(a) / static_cast<float>(o)));
            p[3] = static_cast<std::uint8_t>(std::lround(255.0f * static_cast<float>(o) / (kSuper * kSuper)));
            if (p[3] >= 128) c0 = std::min(c0, x), c1 = std::max(c1, x + 1), r0 = std::min(r0, y), r1 = std::max(r1, y + 1);
        }
    // onto a page the size of the big font's texture (t2w x t2h: what the glyph table counts in): its ink where the 8's is in
    // its cell (columns from ix0, rows from iy0)
    const int pw = static_cast<int>(std::lround(rdf(big + 0x418u))), ph = static_cast<int>(std::lround(rdf(big + 0x41Cu)));
    const int ink = c1 - c0, gw = std::max(e.w, ix0 + ink + 1);
    if (ink <= 0 || r1 <= r0 || pw < gw || ph < e.h) {
        static int told = 0;
        if (told++ < 2) std::fprintf(stderr, "[position_zero] no room: %d (ink %d) x %d on %d x %d\n", gw, ink, e.h, pw, ph);
        return false;
    }
    auto page = std::make_shared<DecodedTexture>();
    page->width = pw, page->height = ph;
    page->rgba.assign(static_cast<std::size_t>(pw) * ph * 4, 0);
    // (its ink's top row on the 8's: the rows a texel or so of soft edge above it come along, to row 0 at most)
    const int lift = std::min(r0, iy0);
    for (int y = r0 - lift; y < ch && y - r0 + iy0 < e.h; ++y)
        std::memcpy(&page->rgba[(static_cast<std::size_t>(y - r0 + iy0) * pw + ix0) * 4], &cell[(static_cast<std::size_t>(y) * cw + c0) * 4], static_cast<std::size_t>(ink) * 4);
    Made m;
    m.big_info = big_info, m.big_image = bi.ImageData(), m.page = std::move(page);
    m.w = static_cast<float>(gw), m.h = static_cast<float>(e.h), m.advance = rdf(eight + 0x14u), m.offset = rdf(eight + 0x18u);
    g_made = std::move(m);
    std::fprintf(stderr, "[position_zero] the big digits' 0 from FONT_HUD's: ink %d x %d texels (the 8's %d x %d), outline %.1f, enlarged x %.2f\n", ink, r1 - r0,
                 ix1 - ix0, ink_h, static_cast<double>(outline), static_cast<double>(k));
    return true;
}

}  // namespace

void install() {
    if (!native::modern_mode::on()) return;
    const std::uint32_t big = find_font(false, kBigFont), hud = find_font(true, kHudTexture);
    if (!big || !hud) return;
    const std::uint32_t slot = big + 0x8u + '0' * 4u;
    if (ps2::ld32(slot) == kGlyph && g_made.page && g_made.big_info == ps2::ld32(big + 0x414u)) return;
    if (ps2::ld32(slot) && ps2::ld32(slot) != kGlyph) return;  // (the font has its own 0)
    if (!make(big, hud)) return;
    const float height = rdf(big + 0x41Cu);  // t2h: the texture's rows, as the glyph table counts them
    ps2::st16(kGlyph, '0'), ps2::st16(kGlyph + 2u, 0);
    wrf(kGlyph + 4u, 0.0f), wrf(kGlyph + 8u, height), wrf(kGlyph + 0xCu, g_made.w), wrf(kGlyph + 0x10u, g_made.h);
    wrf(kGlyph + 0x14u, g_made.advance), wrf(kGlyph + 0x18u, g_made.offset), ps2::st32(kGlyph + 0x1Cu, 0);
    ps2::st32(slot, kGlyph);
}

TextureRef page(std::uint32_t texture_info) {
    if (!g_made.page || texture_info != g_made.big_info) return nullptr;
    return prepare_texture_image(texture_info, g_made.page);
}

}  // namespace native::position_zero
