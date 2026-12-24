#include "texture_decode.hpp"

#include <algorithm>
#include <array>

namespace native {

namespace {

constexpr int kPSMCT32 = 0x00, kPSMT8 = 0x13, kPSMT4 = 0x14;

// GS page layouts, as runtime/src/gs/gs.cpp build_tables(): PSMCT32 64x32, PSMT8 128x64, PSMT4 128x128 (nibbles).
struct Tables {
    std::uint32_t off32[32][64], off8[64][128], off4[128][128];
    Tables() {
        static const int block32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23},
                                          {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
        static const int column32[2][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}};
        static const int block16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
                                          {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
        static const int column_word[2][2][8] = {{{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}},
                                                 {{8, 9, 12, 13, 0, 1, 4, 5}, {10, 11, 14, 15, 2, 3, 6, 7}}};
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 64; ++x)
                off32[y][x] = block32[y / 8][x / 8] * 256 + ((y & 7) / 2) * 64 + column32[y & 1][x & 7] * 4;
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 128; ++x) {
                const int block = block32[(y / 16) & 3][(x / 16) & 7];
                const int wx = x % 16, column = (y % 16) / 4, wy = y % 4;
                const int table = ((wy & 2) >> 1) ^ ((y / 4) & 1);
                const int byte = ((wx & 8) >> 2) + ((wy & 2) >> 1);
                off8[y][x] = block * 256 + column * 64 + column_word[table][wy & 1][wx & 7] * 4 + byte;
            }
        for (int y = 0; y < 128; ++y)
            for (int x = 0; x < 128; ++x) {
                const int block = block16[(y / 16) & 7][(x / 32) & 3];
                const int wx = x % 32, column = (y % 16) / 4, wy = y % 4;
                const int nibble = ((wx & 0x18) + ((wy & 2) << 1)) / 4;
                const int table = ((wy & 2) >> 1) ^ (column & 1);
                off4[y][x] = (column * 64 + block * 256 + column_word[table][wy & 1][wx & 7] * 4) * 2 + nibble;
            }
    }
};

const Tables &tables() {
    static const Tables t;
    return t;
}

std::uint32_t page_address(int bw, int x, int y, int pw, int ph) {
    const int per_row = std::max(1, bw * 64 / pw);
    return static_cast<std::uint32_t>(((x / pw) + (y / ph) * per_row) * 8192);
}

std::array<std::uint8_t, 4> gs_rgba(std::uint32_t word) {
    const std::uint8_t a = static_cast<std::uint8_t>(word >> 24);
    return {static_cast<std::uint8_t>(word), static_cast<std::uint8_t>(word >> 8), static_cast<std::uint8_t>(word >> 16),
            static_cast<std::uint8_t>(std::min(255, a * 2))};
}

// Indices of a PSMT8/PSMT4 image stored as uploaded through PSMCT32 (Is32BitSwizzelled).
std::vector<std::uint8_t> unswizzle(std::uint32_t src, int w, int h, int psm, int tbw) {
    const Tables &t = tables();
    const int w32 = std::max(w / 2, 1), h32 = std::max(psm == kPSMT8 ? h / 2 : h / 4, 1);
    const int bw32 = std::max(1, tbw / 2);
    std::vector<std::uint8_t> mem(std::max<std::size_t>(page_address(bw32, w32 - 1, h32 - 1, 64, 32) + 8192, 8192));
    for (int y = 0; y < h32; ++y)
        for (int x = 0; x < w32; ++x) {
            const std::uint32_t word = guest::rd<std::uint32_t>(src + static_cast<std::uint32_t>((y * w32 + x) * 4));
            const std::uint32_t at = page_address(bw32, x, y, 64, 32) + t.off32[y & 31][x & 63];
            std::copy_n(reinterpret_cast<const std::uint8_t *>(&word), 4, mem.begin() + at);
        }
    std::vector<std::uint8_t> idx(static_cast<std::size_t>(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            std::uint8_t v = 0;
            if (psm == kPSMT8) {
                const std::uint32_t at = page_address(tbw, x, y, 128, 64) + t.off8[y & 63][x & 127];
                v = at < mem.size() ? mem[at] : 0;
            } else {
                const std::uint32_t n = page_address(tbw, x, y, 128, 128) * 2 + t.off4[y & 127][x & 127];
                const std::uint8_t b = n / 2 < mem.size() ? mem[n / 2] : 0;
                v = (n & 1) ? b >> 4 : b & 15;
            }
            idx[static_cast<std::size_t>(y) * w + x] = v;
        }
    return idx;
}

}

bool decode_texture(guest::TextureInfo info, DecodedTexture &out) {
    out = {};
    const int w = info.Width(), h = info.Height(), psm = info.PixelStorageMode() & 0xFF;
    const std::uint32_t image = info.ImageData(), clut = info.PaletteData();
    if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || !image) return false;
    out.name_hash = info.NameHash();
    out.width = w;
    out.height = h;
    out.rgba.resize(static_cast<std::size_t>(w) * h * 4);
    if (psm == kPSMCT32) {
        for (int i = 0; i < w * h; ++i) {
            const auto p = gs_rgba(guest::rd<std::uint32_t>(image + static_cast<std::uint32_t>(i * 4)));
            std::copy(p.begin(), p.end(), out.rgba.begin() + i * 4);
        }
        return true;
    }
    if (psm != kPSMT8 && psm != kPSMT4) {
        out = {};
        return false;
    }
    // TextureImageInfo of the base level: TextureBufferWidth at +2, Is32BitSwizzelled at +3.
    const int tbw = std::max<int>(2, guest::rd<std::uint8_t>(info.ImageInfos_addr(0) + 2));
    const bool swizzled = guest::rd<std::uint8_t>(info.ImageInfos_addr(0) + 3) != 0;
    std::vector<std::uint8_t> idx;
    if (swizzled) {
        idx = unswizzle(image, w, h, psm, tbw);
    } else {
        idx.resize(static_cast<std::size_t>(w) * h);
        for (int i = 0; i < w * h; ++i) {
            if (psm == kPSMT8) {
                idx[i] = guest::rd<std::uint8_t>(image + static_cast<std::uint32_t>(i));
            } else {
                const std::uint8_t b = guest::rd<std::uint8_t>(image + static_cast<std::uint32_t>(i / 2));
                idx[i] = (i & 1) ? b >> 4 : b & 15;
            }
        }
    }
    const int count = psm == kPSMT8 ? 256 : 16;
    const int stored = std::max(0, static_cast<int>(info.PaletteSize()) / 4);
    std::vector<std::array<std::uint8_t, 4>> pal(count);
    for (int i = 0; i < count; ++i) {
        // CSM1: entries 8-15 and 16-23 of every 32 are swapped in GS order.
        const int src = count >= 32 ? ((i & ~0x18) | ((i & 0x08) << 1) | ((i & 0x10) >> 1)) : i;
        pal[i] = src < stored && clut ? gs_rgba(guest::rd<std::uint32_t>(clut + static_cast<std::uint32_t>(src * 4)))
                                      : std::array<std::uint8_t, 4>{0, 0, 0, 0};
    }
    for (int i = 0; i < w * h; ++i) std::copy(pal[idx[i]].begin(), pal[idx[i]].end(), out.rgba.begin() + i * 4);
    return true;
}

}
