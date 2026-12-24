// H104 (the lead 2026-11-16): letters in the championship trees' event boxes. Their font, FONT_EVENTNUMBERS, has the
// digits only (0-9: 256 x 256 texels, glyph cells 98 texels tall, the ink rows 19..80, light grey (224) inside a black
// outline about 2.5 texels wide); S1's box reads "S1", and the car classes A..E will come later. A menu font scaled up to
// the digits' height was blurry (FONT_IMPACTNORMAL's glyphs are 43 texels tall), so the letters are made here once, at the
// digits' size: each letter's grey fill taken from FONT_IMPACTNORMAL (upright Impact, as the main menu's options), sampled
// bilinearly 4 x 4 per texel and cut at half (sharp edges at any size), the black outline grown around it as wide as the
// digits' (2 texels), then averaged down (antialiased edges); each letter stretched across to the digits' width (42) and its
// strokes thinned to theirs (12) (the lead: thinner; "E3": the E narrow, its arms short beside the 3); exactly the digits' rows (ink 19..80, fill 21..78: the lead,
// "not the same height" with a 2.5 outline). Built from the loaded game textures each time the front end loads them:
// nothing of the game is kept in the port.
// Where they go: a page of their own, 256 x 256 (two rows of 98-texel cells), below FONT_EVENTNUMBERS' texture (the texture
// has no room for them): their glyphs (tTTGlyph, in the reserve) have mPosY 256 + their row's top, so the game's own text code lays them out
// (advance, centring) and gives their quads T >= 1; compose.cpp draws such a quad of that texture with this page instead.
// Modern mode only (the glyphs are set only there; the game's memory otherwise untouched).

#include "event_letters.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "texture_decode.hpp"

#include "ps2/memory.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace native::event_letters {

namespace {

constexpr std::uint32_t kLoadedFonts = game::Font_LoadedFonts;  // bTList<Font> Font::LoadedFonts (its head node)
constexpr std::uint32_t kMenuFont = 0x5F3A4A3Cu;                 // bStringHash("FONT_IMPACTNORMAL")
// Font: bTNode (next, prev), tTTGlyph *CharacterLookupTable[256] +0x8, tTTFontHeader *Header +0x408 (mHashID +0x8),
// TextureInfo *pTextureInfo +0x414. tTTGlyph (0x20): mID +0 (short), mNumKerningPairs +2 (short), mPosX +4, mPosY +8,
// mWidth +0xC, mHeight +0x10, mAdvance +0x14, mOffset +0x18, mKerningTable +0x1C (texels)
constexpr char kLetters[] = "SABCDE";
constexpr int kCount = sizeof kLetters - 1;
constexpr std::uint32_t kGlyphs = native::modern_memory::kScratch + 0x900u;  // our tTTGlyphs (kCount x 0x20, the reserve)
static_assert(kCount * 0x20 <= 0x100);
constexpr int kPage = 256, kCell = 98;                  // the page (texels; as the digits' texture) and the digits' cell height
constexpr float kInkTop = 19.0f, kInkHeight = 62.0f;    // the digits' ink rows in their cells (outline included)
constexpr float kOutline = 2.0f;                        // the digits' black outline, texels (their fill rows 21..78: 58)
constexpr float kInkWidth = 42.0f;                      // the digits' ink width (0, 2, 3, 5..9: 41-45; the lead: "E3" proportions)
constexpr float kStem = 12.0f;                          // the digits' stroke width across (their vertical strokes, fill: 11-12)
constexpr int kSuper = 4;                               // samples per texel across and down
constexpr int kGap = 2;                                 // empty texels between cells (no bleeding under bilinear filtering)
constexpr int kRows = 2;                                // the page's rows of cells (6 letters of ~43 texels: two rows of 98)

float rdf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }
void wrf(std::uint32_t a, float v) { std::uint32_t w; std::memcpy(&w, &v, 4); ps2::st32(a, w); }

std::uint32_t find_font(std::uint32_t hash) {
    int guard = 0;
    for (std::uint32_t f = ps2::ld32(kLoadedFonts); f && f != kLoadedFonts && guard < 64; f = ps2::ld32(f), ++guard) {
        const std::uint32_t header = ps2::ld32(f + 0x408u);
        if (header && ps2::ld32(header + 0x8u) == hash) return f;
    }
    return 0;
}

struct Glyph {
    float x = 0, y = 0, w = 0, advance = 0;  // on the page (y: its row's top)
};
struct Made {
    std::uint32_t source_info = 0, source_image = 0;  // the menu font's TextureInfo and its image (made again when either changes)
    std::shared_ptr<const DecodedTexture> page;
    Glyph glyphs[kCount];
};
Made g_made;

// one letter of the menu font (its glyph `g`, the decoded texture `src`) drawn into `cell` (w x kCell RGBA): its fill made
// as tall as the digits' fill, stretched across by `widen`, its strokes thinned by `thin` texels a side (across only), the
// digits' outline around it. Its width (texels; 0: none).
int draw_letter(const DecodedTexture &src, std::uint32_t g, float widen, float thin, std::vector<std::uint8_t> &cell, int gap0 = 0, int gap1 = 0) {
    const int gx = static_cast<int>(rdf(g + 4u)), gy = static_cast<int>(rdf(g + 8u));
    const int gw = static_cast<int>(rdf(g + 0xCu)), gh = static_cast<int>(rdf(g + 0x10u));
    // the font's fill colour and alpha (its brightest texel: the digits' and the menus' are the same grey)
    int fill_grey = 1, fill_alpha = 1;
    const auto texel = [&](int x, int y) -> const std::uint8_t * {
        if (x < 0 || y < 0 || x >= gw || y >= gh || gx + x >= src.width || gy + y >= src.height) return nullptr;
        return &src.rgba[(static_cast<std::size_t>(gy + y) * src.width + (gx + x)) * 4];
    };
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x)
            if (const std::uint8_t *t = texel(x, y); t && t[3] > 128 && t[0] > fill_grey) fill_grey = t[0], fill_alpha = t[3];
    // fill-ness of a texel: grey inside, black outline, clear outside -> 1, 0, 0
    const auto fill = [&](int x, int y) {
        const std::uint8_t *t = texel(x, y);
        return t ? std::min(1.0f, static_cast<float>(t[0]) / static_cast<float>(fill_grey)) * (static_cast<float>(t[3]) / static_cast<float>(fill_alpha)) : 0.0f;
    };
    int fx0 = gw, fx1 = 0, fy0 = gh, fy1 = 0;  // the fill's box in the cell
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x)
            if (fill(x, y) > 0.5f) fx0 = std::min(fx0, x), fx1 = std::max(fx1, x + 1), fy0 = std::min(fy0, y), fy1 = std::max(fy1, y + 1);
    if (fx1 <= fx0 || fy1 <= fy0) return 0;
    // the fill as tall as the digits' (their ink less the outline); across k * widen
    const float k = (kInkHeight - 2.0f * kOutline) / static_cast<float>(fy1 - fy0), kx = k * widen;
    const int w = static_cast<int>(std::lround(static_cast<float>(fx1 - fx0) * kx + 2.0f * kOutline)) + 2;
    if (w > kPage) return 0;
    const int sw = w * kSuper, sh = kCell * kSuper;
    std::vector<std::uint8_t> in(static_cast<std::size_t>(sw) * sh), out(in.size());
    for (int Y = 0; Y < sh; ++Y) {
        const float sy = static_cast<float>(fy0) + ((static_cast<float>(Y) + 0.5f) / kSuper - kInkTop - kOutline) / k - 0.5f;
        if (sy < static_cast<float>(fy0) - 2.0f || sy > static_cast<float>(fy1) + 1.0f) continue;
        const int y = static_cast<int>(std::floor(sy));
        const float ty = sy - static_cast<float>(y);
        for (int X = 0; X < sw; ++X) {
            const float sx = static_cast<float>(fx0) + ((static_cast<float>(X) + 0.5f) / kSuper - 1.0f - kOutline) / kx - 0.5f;
            const int x = static_cast<int>(std::floor(sx));
            const float tx = sx - static_cast<float>(x);
            const float v = fill(x, y) * (1 - tx) * (1 - ty) + fill(x + 1, y) * tx * (1 - ty) + fill(x, y + 1) * (1 - tx) * ty + fill(x + 1, y + 1) * tx * ty;
            in[static_cast<std::size_t>(Y) * sw + X] = v >= 0.5f;
        }
    }
    // (the C made from the digits' 0) its rows gap0..gap1 (texels) opened right of the middle
    for (int Y = gap0 * kSuper; Y < gap1 * kSuper && Y < sh; ++Y)
        for (int X = sw / 2; X < sw; ++X) in[static_cast<std::size_t>(Y) * sw + X] = 0;
    // thinner strokes: every fill run cut by `thin` at both its ends, along the rows only, so the height stays the digits'
    if (const int t = static_cast<int>(std::lround(thin * kSuper)); t > 0) {
        std::vector<std::uint8_t> cut(in.size(), 0);
        for (int Y = 0; Y < sh; ++Y)
            for (int X = 0; X < sw; ++X) {
                bool keep = in[static_cast<std::size_t>(Y) * sw + X] != 0;
                for (int d = -t; keep && d <= t; ++d) keep = X + d >= 0 && X + d < sw && in[static_cast<std::size_t>(Y) * sw + (X + d)];
                cut[static_cast<std::size_t>(Y) * sw + X] = keep;
            }
        in = std::move(cut);
    }
    // the outline: the fill grown by kOutline (a disc around each of its edge samples)
    const int r = static_cast<int>(std::lround(kOutline * kSuper));
    out = in;
    for (int Y = 0; Y < sh; ++Y)
        for (int X = 0; X < sw; ++X) {
            const auto at = [&](int x, int y) { return x >= 0 && y >= 0 && x < sw && y < sh && in[static_cast<std::size_t>(y) * sw + x]; };
            if (!at(X, Y) || (at(X + 1, Y) && at(X - 1, Y) && at(X, Y + 1) && at(X, Y - 1))) continue;
            for (int dy = -r; dy <= r; ++dy)
                for (int dx = -r; dx <= r; ++dx)
                    if (dx * dx + dy * dy <= r * r && X + dx >= 0 && Y + dy >= 0 && X + dx < sw && Y + dy < sh)
                        out[static_cast<std::size_t>(Y + dy) * sw + (X + dx)] = 1;
        }
    // averaged down: alpha = the outline's cover, grey = the fill's share of it
    // (only the digits' ink rows: a round letter's 1-row overshoot cut, so every letter is exactly their height; the lead)
    cell.assign(static_cast<std::size_t>(w) * kCell * 4, 0);
    const int ink0 = static_cast<int>(kInkTop), ink1 = static_cast<int>(kInkTop + kInkHeight);
    for (int y = ink0; y < ink1; ++y)
        for (int x = 0; x < w; ++x) {
            int f = 0, o = 0;
            for (int b = 0; b < kSuper; ++b)
                for (int a = 0; a < kSuper; ++a) {
                    const std::size_t i = static_cast<std::size_t>(y * kSuper + b) * sw + (x * kSuper + a);
                    f += in[i], o += out[i];
                }
            if (!o) continue;
            std::uint8_t *p = &cell[(static_cast<std::size_t>(y) * w + x) * 4];
            const auto grey = static_cast<std::uint8_t>(std::lround(static_cast<float>(fill_grey) * static_cast<float>(f) / static_cast<float>(o)));
            p[0] = p[1] = p[2] = grey;
            p[3] = static_cast<std::uint8_t>(std::lround(static_cast<float>(fill_alpha) * static_cast<float>(o) / (kSuper * kSuper)));
        }
    return w;
}

// a drawn letter's ink columns [x0, x1) and its stroke width across (the median of its fill runs narrower than 0.6 of it
// in the middle rows: the vertical strokes)
void measure(const std::vector<std::uint8_t> &cell, int w, int &x0, int &x1, float &stem, float percentile = 0.5f) {
    x0 = w, x1 = 0;
    for (int y = 0; y < kCell; ++y)
        for (int x = 0; x < w; ++x)
            if (cell[(static_cast<std::size_t>(y) * w + x) * 4 + 3] > 128) x0 = std::min(x0, x), x1 = std::max(x1, x + 1);
    std::vector<int> runs;
    for (int y = 26; y < 74; ++y) {
        int run = 0;
        for (int x = 0; x <= w; ++x) {
            const std::uint8_t *p = x < w ? &cell[(static_cast<std::size_t>(y) * w + x) * 4] : nullptr;
            if (p && p[3] > 128 && p[0] > 150) {
                ++run;
            } else {
                if (run && static_cast<float>(run) < 0.6f * static_cast<float>(x1 - x0)) runs.push_back(run);
                run = 0;
            }
        }
    }
    std::sort(runs.begin(), runs.end());
    stem = runs.empty() ? kStem : static_cast<float>(runs[std::min(runs.size() - 1, static_cast<std::size_t>(static_cast<float>(runs.size()) * percentile))]);
}

// the share of a letter's stroke widths taken as its stroke (measure): the median, but for the A its upper quarter (the lead:
// "A a bit fat": its legs splay out, 14 texels at the foot against 9-10 in the middle; the digits' strokes are 11-12 all along)
float stroke_percentile(char letter) { return letter == 'A' ? 0.75f : 0.5f; }

// the C cut from the digits' own 0 (the lead: Impact's round C still looked small beside the digits, even stretched): the 0
// (FONT_EVENTNUMBERS, `zero` its glyph) with its right stroke opened over rows 44..56 (where Impact's C opens, 40..61 % of
// the fill): the digits' corners, strokes and outline exactly. Into the page at (x0, y0); its ink width.
int make_c_from_zero(const DecodedTexture &digits, std::uint32_t zero, int x0, int y0, DecodedTexture &page) {
    std::vector<std::uint8_t> cell;
    const int w = draw_letter(digits, zero, 1.0f, 0.0f, cell, 44, 56);
    if (!w) return 0;
    int i0 = 0, i1 = 0;
    float stem = 0;
    measure(cell, w, i0, i1, stem);
    const int iw = i1 - i0;
    if (iw <= 0 || x0 + iw > kPage) return 0;
    for (int y = 0; y < kCell; ++y)
        std::memcpy(&page.rgba[(static_cast<std::size_t>(y0 + y) * page.width + x0) * 4], &cell[(static_cast<std::size_t>(y) * w + i0) * 4], static_cast<std::size_t>(iw) * 4);
    std::fprintf(stderr, "[event_letters] C: the digits' 0 opened on the right: %d texels wide\n", iw);
    return iw;
}

// one letter as the digits are (the lead, "E3": an E narrow beside the 3, its arms short): as WIDE as they are (kInkWidth:
// Impact's E / C / S are narrower) and its vertical strokes as THICK (kStem): stretched across, then thinned, both found by a
// few tries (stretching thickens the strokes, thinning narrows the letter). Into the page at (x0, y0); its ink width.
int make_letter(const DecodedTexture &src, std::uint32_t g, int x0, int y0, DecodedTexture &page) {
    std::vector<std::uint8_t> cell;
    // the unstretched fill width (one draw with no change), from which the first stretch
    int w = draw_letter(src, g, 1.0f, 0.0f, cell);
    if (!w) return 0;
    int i0 = 0, i1 = 0;
    float stem = 0;
    const float pct = stroke_percentile(static_cast<char>(ps2::ld16(g)));
    measure(cell, w, i0, i1, stem, pct);
    const float base = static_cast<float>(i1 - i0) - 2.0f * kOutline;  // its fill width unstretched
    float thin = 0.0f, widen = 1.0f;
    for (int tries = 0; tries < 8; ++tries) {
        widen = std::max(1.0f, (kInkWidth - 2.0f * kOutline + 2.0f * thin) / base);
        w = draw_letter(src, g, widen, thin, cell);
        measure(cell, w, i0, i1, stem, pct);
        if (std::fabs(stem - kStem) <= 1.0f) break;
        thin = std::clamp(thin + (stem - kStem) * 0.5f, 0.0f, 12.0f);
    }
    // its ink only (the thinning leaves empty columns at the sides)
    const int iw = i1 - i0;
    if (iw <= 0 || x0 + iw > kPage) return 0;
    for (int y = 0; y < kCell; ++y)
        std::memcpy(&page.rgba[(static_cast<std::size_t>(y0 + y) * page.width + x0) * 4], &cell[(static_cast<std::size_t>(y) * w + i0) * 4], static_cast<std::size_t>(iw) * 4);
    static int told = 0;
    if (told++ < kCount) std::fprintf(stderr, "[event_letters] %c: stretched x %.2f, thinned %.1f a side: %d texels wide, strokes %.0f\n",
                                      static_cast<char>(ps2::ld16(g)), static_cast<double>(widen), static_cast<double>(thin), iw, static_cast<double>(stem));
    return iw;
}

// the page and the glyphs' places, from the loaded menu font (again when its texture changed)
bool make() {
    const std::uint32_t menu = find_font(kMenuFont);
    const std::uint32_t info = menu ? ps2::ld32(menu + 0x414u) : 0;
    if (!info) return false;
    const guest::TextureInfo ti{info};
    if (g_made.page && g_made.source_info == info && g_made.source_image == ti.ImageData()) return true;
    DecodedTexture src, digits;
    if (!decode_texture(ti, src) || src.width <= 0 || src.height <= 0) return false;
    // (the C from the digits' 0: their font's texture and its glyph)
    const std::uint32_t numbers = find_font(kEventNumbersFont);
    const std::uint32_t numbers_info = numbers ? ps2::ld32(numbers + 0x414u) : 0, zero = numbers ? ps2::ld32(numbers + 0x8u + '0' * 4u) : 0;
    const bool have_zero = numbers_info && zero && decode_texture(guest::TextureInfo{numbers_info}, digits) && digits.width > 0;
    auto page = std::make_shared<DecodedTexture>();
    page->width = page->height = kPage;
    page->rgba.assign(static_cast<std::size_t>(kPage) * kPage * 4, 0);
    Made m;
    int x = 0, row = 0;
    for (int i = 0; i < kCount; ++i) {
        const std::uint32_t g = ps2::ld32(menu + 0x8u + static_cast<std::uint8_t>(kLetters[i]) * 4u);
        if (x + static_cast<int>(kInkWidth) + 8 > kPage && row + 1 < kRows) x = 0, ++row;  // (the next row of cells)
        const int w = kLetters[i] == 'C' && have_zero ? make_c_from_zero(digits, zero, x, row * kCell, *page)
                      : g                          ? make_letter(src, g, x, row * kCell, *page)
                                                   : 0;
        // the advance: the digits' (their ink width + about 7: "1" 29 -> 36, "3" 43 -> 49)
        m.glyphs[i] = Glyph{static_cast<float>(x), static_cast<float>(row * kCell), static_cast<float>(w), static_cast<float>(w + 6)};
        x += w + kGap;
    }
    m.source_info = info, m.source_image = ti.ImageData(), m.page = std::move(page);
    g_made = std::move(m);
    static int told = 0;
    if (told++ < 4) std::fprintf(stderr, "[event_letters] %s made at the digits' size (%d rows of cells)\n", kLetters, row + 1);
    return true;
}

}  // namespace

bool install() {
    if (!native::modern_mode::on()) return false;
    const std::uint32_t font = find_font(kEventNumbersFont);
    if (!font || !make()) return false;
    for (int i = 0; i < kCount; ++i) {
        const Glyph &g = g_made.glyphs[i];
        const std::uint32_t at = kGlyphs + static_cast<std::uint32_t>(i) * 0x20u, slot = font + 0x8u + static_cast<std::uint8_t>(kLetters[i]) * 4u;
        if (g.w <= 0) continue;
        ps2::st16(at, static_cast<std::uint16_t>(kLetters[i])), ps2::st16(at + 2u, 0);  // mID, no kerning pairs
        wrf(at + 4u, g.x), wrf(at + 8u, static_cast<float>(kPage) + g.y), wrf(at + 0xCu, g.w), wrf(at + 0x10u, static_cast<float>(kCell));
        wrf(at + 0x14u, g.advance), wrf(at + 0x18u, 0.0f), ps2::st32(at + 0x1Cu, 0);
        ps2::st32(slot, at);
    }
    return true;
}

TextureRef page(std::uint32_t texture_info) {
    if (!g_made.page) return nullptr;
    return prepare_texture_image(texture_info, g_made.page);
}

}  // namespace native::event_letters
