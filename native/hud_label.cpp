// H49: in Modern mode, a small label beside the rear-view mirror naming the handling mode: "Classic" (DrivingStyle 0),
// "Extreme" (1) or "Debug" (modern_mode's debug handling: extreme plus the car's tuning file), in the game's own font.
// It is drawn into the picture after the display read-out (gpu_renderer.cpp encode_op, op 2) by a compute pass: the
// glyphs are the game's (a loaded Font: its texture, decoded as every texture is, and its glyph table: texel rectangles,
// advances), laid out as FlailerTextChunk::RenderCharacter lays them out (each glyph's quad at the pen, mWidth x mHeight
// texels, the pen moving by mAdvance; the texture padded to powers of two, a half texel in). The game draws nothing more
// and nothing of its memory changes, so play is unchanged (Original mode: not drawn at all).
// Where: the first player's mirror view (Player::RearViewMirrorViewID +0x18 -> eViews[id] -> pRenderTarget0 -> Scissor
// X / Y / W / H, frame buffer GS pixels), the label 4 GS pixels right of it, centred on its height; no mirror target:
// above the middle of the top edge. NFS_LABEL_HEIGHT=<GS pixels> (10): the letters' height; NFS_LABEL_FONT=<hash, hex>:
// which of the loaded fonts (default: the smallest that has the letters; the fonts are listed once in the log).

#include "hud_label.hpp"
#include "ps2/gpu_access.hpp"
#include "players.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_mode.hpp"
#include "release_build.hpp"
#include "texture_decode.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace native::modern_mode {
bool debug_handling() __attribute__((weak));  // (native/modern_mode.cpp, the master's D-pad switch; absent: no "Debug")
}

namespace native::hud_label {

namespace {

constexpr std::uint32_t kEViews = game::eViews;           // eView eViews[10], 0x80 each
constexpr std::uint32_t kDrivingStyle = game::Player_DrivingStyle, kRearViewId = game::Player_RearViewMirrorViewID;  // Player: PlayerSettings (beta +0x1C).DrivingStyle
constexpr std::uint32_t kLoadedFonts = game::Font_LoadedFonts;      // bTList<Font> Font::LoadedFonts (its head node)
// Font: bTNode (next, prev), tTTGlyph *CharacterLookupTable[256] +0x8, tTTFontHeader *Header +0x408 (mHashID +0x8),
// TextureInfo *pTextureInfo +0x414, float t2w +0x418, t2h +0x41C, FontHeight +0x420
// tTTGlyph: mPosX +4, mPosY +8, mWidth +0xC, mHeight +0x10, mAdvance +0x14 (texels)
constexpr int kMaxGlyphs = 48, kHeader = 16, kGlyphWords = 8;  // (24 until 2026-11-25: the handling panel's help lines)

const char kShader[] = R"(
@group(0) @binding(0) var<storage, read_write> picture: array<u32>;
@group(0) @binding(1) var<storage, read> p: array<u32>;
@group(0) @binding(2) var<storage, read> font: array<u32>;

// header: 0 x0, 1 y0 (picture samples), 2 width, 3 height (samples), 4 picture width, 5 picture height, 6 first word,
// 7 glyphs (0: the rectangle filled with the colour in 12, RGBA8, blended by its alpha; 13 = 1: only within half of
// f32 16 GS pixels of the line from (f32 17, 18) to (19, 20), GS pixels from the origin), 8 texture width, 9 texture
// height, 10 samples per GS pixel across, 11 down (f32 bits: 10, 11); then per
// glyph (f32): x, y, w, h (GS pixels from the label's origin), u, v, uw, vh (texels)
fn texel(x: i32, y: i32) -> vec4<f32> {
    let w = i32(p[8]);
    let h = i32(p[9]);
    let t = font[u32(clamp(y, 0, h - 1) * w + clamp(x, 0, w - 1))];
    return vec4<f32>(f32(t & 255u), f32((t >> 8u) & 255u), f32((t >> 16u) & 255u), f32(t >> 24u)) / 255.0;
}

fn sample(gx: f32, gy: f32) -> vec4<f32> {  // the label's colour and coverage at (gx, gy) GS pixels from its origin
    for (var i = 0u; i < p[7]; i++) {
        let at = 16u + i * 8u;
        let r = vec4<f32>(bitcast<f32>(p[at]), bitcast<f32>(p[at + 1u]), bitcast<f32>(p[at + 2u]), bitcast<f32>(p[at + 3u]));
        if (gx < r.x || gy < r.y || gx >= r.x + r.z || gy >= r.y + r.w) { continue; }
        let s = vec4<f32>(bitcast<f32>(p[at + 4u]), bitcast<f32>(p[at + 5u]), bitcast<f32>(p[at + 6u]), bitcast<f32>(p[at + 7u]));
        // (bilinear within the glyph's own texels: a sample at its edge must not take the next glyph's on the font page,
        // the thin lines beside letters and between words when the text is drawn larger)
        let lo = vec2<i32>(i32(floor(s.x - 0.5)), i32(floor(s.y - 0.5)));
        let hi = lo + vec2<i32>(max(i32(ceil(s.z)) - 1, 0), max(i32(ceil(s.w)) - 1, 0));
        let u = clamp(s.x + (gx - r.x) / r.z * s.z - 0.5, f32(lo.x), f32(hi.x));
        let v = clamp(s.y + (gy - r.y) / r.w * s.w - 0.5, f32(lo.y), f32(hi.y));
        let fx = fract(u);
        let fy = fract(v);
        let ix = i32(floor(u));
        let iy = i32(floor(v));
        let ix1 = min(ix + 1, hi.x);
        let iy1 = min(iy + 1, hi.y);
        let top = mix(texel(ix, iy), texel(ix1, iy), fx);
        let bottom = mix(texel(ix, iy1), texel(ix1, iy1), fx);
        return mix(top, bottom, fy);
    }
    return vec4<f32>(0.0);
}

@compute @workgroup_size(8, 8)
fn label(@builtin(global_invocation_id) gid: vec3<u32>) {
    if (gid.x >= p[2] || gid.y >= p[3]) { return; }
    let x = p[0] + gid.x;
    let y = p[1] + gid.y;
    if (x >= p[4] || y >= p[5]) { return; }
    if (p[7] == 0u) {  // a filled rectangle (or a line in it)
        if (p[13] == 1u) {
            let q = vec2<f32>((f32(gid.x) + 0.5) / bitcast<f32>(p[10]), (f32(gid.y) + 0.5) / bitcast<f32>(p[11]));
            let a = vec2<f32>(bitcast<f32>(p[17]), bitcast<f32>(p[18]));
            let b = vec2<f32>(bitcast<f32>(p[19]), bitcast<f32>(p[20]));
            let ab = b - a;
            let t = clamp(dot(q - a, ab) / max(dot(ab, ab), 1e-6), 0.0, 1.0);
            if (length(q - (a + ab * t)) > bitcast<f32>(p[16]) * 0.5) { return; }
        }
        let at0 = p[6] + y * p[4] + x;
        let d0 = picture[at0];
        let k = vec4<f32>(f32(p[12] & 255u), f32((p[12] >> 8u) & 255u), f32((p[12] >> 16u) & 255u), f32(p[12] >> 24u)) / 255.0;
        let c0 = mix(vec3<f32>(f32(d0 & 255u), f32((d0 >> 8u) & 255u), f32((d0 >> 16u) & 255u)) / 255.0, k.rgb, k.a);
        let o0 = vec3<u32>(round(clamp(c0, vec3<f32>(0.0), vec3<f32>(1.0)) * 255.0));
        picture[at0] = o0.x | (o0.y << 8u) | (o0.z << 16u) | 0xFF000000u;
        return;
    }
    let across = bitcast<f32>(p[10]);
    let down = bitcast<f32>(p[11]);
    let gx = (f32(gid.x) + 0.5) / across;
    let gy = (f32(gid.y) + 0.5) / down;
    var text = sample(gx, gy);
    if (p[14] != 0u) { text = vec4<f32>(text.rgb * vec3<f32>(f32(p[14] & 255u), f32((p[14] >> 8u) & 255u), f32((p[14] >> 16u) & 255u)) / 255.0, text.a); }  // (14: a tint, 0x00BBGGRR)
    let shadow = sample(gx - 1.0, gy - 1.0).a * 0.75;  // a drop shadow one GS pixel down and right
    let at = p[6] + y * p[4] + x;
    let d = picture[at];
    var c = vec3<f32>(f32(d & 255u), f32((d >> 8u) & 255u), f32((d >> 16u) & 255u)) / 255.0;
    c = c * (1.0 - shadow);
    c = mix(c, text.rgb, text.a);
    let o = vec3<u32>(round(clamp(c, vec3<f32>(0.0), vec3<f32>(1.0)) * 255.0));
    picture[at] = o.x | (o.y << 8u) | (o.z << 16u) | 0xFF000000u;
}
)";

constexpr int kEditorSlots = 80;
constexpr int kSlots = 2 + kMaxMarks + kEditorSlots;  // the handling label, the marks, the picture, the editor's overlay (each its own parameters: one queue write each)
constexpr int kFirstEditorSlot = 2 + kMaxMarks;

struct State {
    WGPUComputePipeline pipeline = nullptr;
    WGPUBindGroupLayout layout = nullptr;
    WGPUBuffer params[kSlots] = {};
    WGPUBuffer font = nullptr;
    std::uint32_t font_texture = 0, font_w = 0, font_h = 0;  // the TextureInfo the font buffer holds
    WGPUBuffer picture = nullptr;                             // set_picture's file, its size
    std::string picture_file;
    std::uint32_t picture_w = 0, picture_h = 0;
};

bool make(State &s, WGPUDevice device) {
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = {kShader, WGPU_STRLEN};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &md);
    WGPUBindGroupLayoutEntry e[3] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    e[0].binding = 0, e[0].visibility = WGPUShaderStage_Compute, e[0].buffer.type = WGPUBufferBindingType_Storage;
    e[1].binding = 1, e[1].visibility = WGPUShaderStage_Compute, e[1].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    e[2].binding = 2, e[2].visibility = WGPUShaderStage_Compute, e[2].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 3, ld.entries = e;
    s.layout = wgpuDeviceCreateBindGroupLayout(device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1, pld.bindGroupLayouts = &s.layout;
    WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(device, &pld);
    WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    cd.layout = pl, cd.compute.module = module, cd.compute.entryPoint = {"label", WGPU_STRLEN};
    s.pipeline = wgpuDeviceCreateComputePipeline(device, &cd);
    wgpuPipelineLayoutRelease(pl);
    wgpuShaderModuleRelease(module);
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.size = (kHeader + kMaxGlyphs * kGlyphWords) * 4, bd.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
    for (WGPUBuffer &b : s.params) b = wgpuDeviceCreateBuffer(device, &bd);
    return s.pipeline && s.params[kSlots - 1];
}

// the word for the first player's handling now ("" outside a race)
std::string word(std::uint32_t player) {
    if (native::modern_mode::debug_handling && native::modern_mode::debug_handling()) return "Debug";
    return guest::rd<std::int8_t>(player + kDrivingStyle) ? "Extreme" : "Classic";
}

std::uint32_t glyph(std::uint32_t font, char c) { return guest::rd<std::uint32_t>(font + 0x8 + static_cast<std::uint8_t>(c) * 4u); }

// the loaded font to write with: NFS_LABEL_FONT's hash, else the smallest that has every letter of `letters`
std::uint32_t pick_font(const char *letters = "ClassicExtremeDebug") {
    static const std::uint32_t wanted = [] { const char *v = std::getenv("NFS_LABEL_FONT"); return v ? static_cast<std::uint32_t>(std::strtoul(v, nullptr, 16)) : 0u; }();
    static bool listed = false;
    std::uint32_t best = 0;
    float best_height = 1e9f;
    std::string list;
    int guard = 0;
    for (std::uint32_t f = guest::rd<std::uint32_t>(kLoadedFonts); f && f != kLoadedFonts && guard < 64; f = guest::rd<std::uint32_t>(f), ++guard) {
        const std::uint32_t header = guest::rd<std::uint32_t>(f + 0x408);
        const std::uint32_t hash = header ? guest::rd<std::uint32_t>(header + 0x8) : 0;
        const float height = guest::rd<float>(f + 0x420);
        char item[48];
        std::snprintf(item, sizeof item, " %08X (height %.0f)", hash, static_cast<double>(height));
        list += item;
        if (wanted) {
            if (hash == wanted) return f;
            continue;
        }
        bool all = guest::rd<std::uint32_t>(f + 0x414) != 0;
        for (const char *c = letters; all && *c; ++c) all = glyph(f, *c) != 0;
        if (all && height > 0 && height < best_height) best = f, best_height = height;
    }
    if (!listed && !list.empty()) {
        listed = true;
        std::fprintf(stderr, "[label] the game's fonts:%s (NFS_LABEL_FONT=<hash> picks one)\n", list.c_str());
    }
    return best;
}

// (H83) marks: short texts the front end asks for (customize.cpp: the rim sizes' S / M / L on their swatches), in screen
// (GS frame) pixels, each centred on its point; kept until replaced, drawn while asked for in the last 0.2 s
struct Marks {
    std::mutex lock;
    std::vector<Mark> marks;
    std::chrono::steady_clock::time_point when{};
};
Marks g_marks;

struct Picture {
    std::mutex lock;
    std::string file;
    float x = 0, y = 0, w = 0, h = 0;
    std::chrono::steady_clock::time_point when{};
};
Picture g_picture;

// set_picture's file into s.picture (once per file); false: not there
bool load_picture(State &s, WGPUDevice device, WGPUQueue queue, const std::string &file) {
    if (file == s.picture_file) return s.picture != nullptr;
    s.picture_file = file;
    if (s.picture) wgpuBufferRelease(s.picture), s.picture = nullptr;
    std::FILE *f = std::fopen(file.c_str(), "rb");
    if (!f) {
        std::fprintf(stderr, "[label] no picture %s\n", file.c_str());
        return false;
    }
    std::uint8_t head[8] = {};
    std::vector<std::uint8_t> px;
    if (std::fread(head, 1, 8, f) == 8 && std::memcmp(head, "RGBA", 4) == 0) {
        const std::uint32_t w = head[4] | head[5] << 8, h = head[6] | head[7] << 8;
        px.resize(static_cast<std::size_t>(w) * h * 4);
        if (w && h && std::fread(px.data(), 1, px.size(), f) == px.size()) s.picture_w = w, s.picture_h = h;
        else px.clear();
    }
    std::fclose(f);
    if (px.empty()) return false;
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.size = px.size(), bd.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
    s.picture = wgpuDeviceCreateBuffer(device, &bd);
    wgpuQueueWriteBuffer(queue, s.picture, 0, px.data(), px.size());
    std::fprintf(stderr, "[label] picture %s: %ux%u\n", file.c_str(), s.picture_w, s.picture_h);
    return true;
}

bool load_font(State &s, WGPUDevice device, WGPUQueue queue, std::uint32_t font) {
    // the font's texture, decoded as every texture is (once per TextureInfo)
    const std::uint32_t info = guest::rd<std::uint32_t>(font + 0x414);
    if (info != s.font_texture) {
        DecodedTexture t;
        if (!decode_texture(guest::TextureInfo{info}, t) || t.width <= 0 || t.height <= 0) return false;
        if (s.font) wgpuBufferRelease(s.font);
        WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
        bd.size = t.rgba.size(), bd.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
        s.font = wgpuDeviceCreateBuffer(device, &bd);
        wgpuQueueWriteBuffer(queue, s.font, 0, t.rgba.data(), t.rgba.size());
        s.font_texture = info, s.font_w = static_cast<std::uint32_t>(t.width), s.font_h = static_cast<std::uint32_t>(t.height);
    }
    return true;
}

// one text in `font` (already in s.font) into the picture: its top left at (gx, gy) GS pixels of the picture (centre:
// the text's middle there), `letters` GS pixels tall
void dispatch(State &s, int slot, WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, WGPUBuffer source,
              std::array<std::uint32_t, kHeader + kMaxGlyphs * kGlyphWords> &p);

// The read-out's samples per GS pixel across, and per row (DisplayParams dp: p[7] = down | across << 16, p[3] halved - an
// interlaced read-out shows each surface row twice). (H131 R6) With PS2_OUTPUT (bit 2 of dp[2]) they are not whole.
float scale_across(const std::uint32_t *dp) {
    if (dp[2] & 4u) return ps2::gs::gpu::picture_scale(false);
    return static_cast<float>(std::max<std::uint32_t>(1, dp[7] >> 16));
}
// the displayed rectangle's corner in the frame buffer, GS pixels (dp[0], dp[1]; with PS2_OUTPUT they are samples)
float origin_x(const std::uint32_t *dp) {
    return dp[2] & 4u ? std::round(static_cast<float>(dp[0]) / ps2::gs::gpu::picture_scale(false)) : static_cast<float>(dp[0]);
}
float origin_y(const std::uint32_t *dp) {
    return dp[2] & 4u ? std::round(static_cast<float>(dp[1]) / ps2::gs::gpu::picture_scale(true)) : static_cast<float>(dp[1]);
}
float scale_rows(const std::uint32_t *dp) {
    const float down = dp[2] & 4u ? ps2::gs::gpu::picture_scale(true) : static_cast<float>(std::max<std::uint32_t>(1, dp[7] & 0xFFFFu));
    return dp[3] ? 2 * down : down;
}

// set_picture's picture into the picture: one "glyph", the whole image, fitted into the rectangle (GS pixels of the picture)
void draw_picture(State &s, int slot, WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp,
                  float x, float y, float w, float h) {
    if (!s.picture || !s.picture_w || !s.picture_h || w <= 0 || h <= 0) return;
    const float k = std::min(w / static_cast<float>(s.picture_w), h / static_cast<float>(s.picture_h));
    const float pw = static_cast<float>(s.picture_w) * k, ph = static_cast<float>(s.picture_h) * k;
    y += (h - ph) / 2;  // (left-aligned, centred in height: as the car select's own car logos sit)
    std::array<std::uint32_t, kHeader + kMaxGlyphs * kGlyphWords> p{};
    const float rect[8] = {0.0f, 0.0f, pw, ph, 0.5f, 0.5f, static_cast<float>(s.picture_w), static_cast<float>(s.picture_h)};
    for (int i = 0; i < 8; ++i) p[kHeader + i] = std::bit_cast<std::uint32_t>(rect[i]);
    const float across = scale_across(dp), rows = scale_rows(dp);
    p[0] = static_cast<std::uint32_t>(std::max(0.0f, x) * across), p[1] = static_cast<std::uint32_t>(std::max(0.0f, y) * rows);
    p[2] = static_cast<std::uint32_t>((pw + 2.0f) * across), p[3] = static_cast<std::uint32_t>((ph + 2.0f) * rows);
    p[4] = dp[4], p[5] = dp[5], p[6] = dp[6], p[7] = 1, p[8] = s.picture_w, p[9] = s.picture_h;
    p[10] = std::bit_cast<std::uint32_t>(across), p[11] = std::bit_cast<std::uint32_t>(rows);
    dispatch(s, slot, device, queue, enc, picture, s.picture, p);
}

void draw_text(State &s, int slot, WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp,
               std::uint32_t font, const std::string &text, float letters, float gx, float gy, bool centre, std::uint32_t tint = 0) {
    // the glyphs, laid out as RenderCharacter lays them (texels -> GS pixels by the label's height)
    const float t2w = guest::rd<float>(font + 0x418), t2h = guest::rd<float>(font + 0x41C);  // (set once the font has its texture)
    std::uint32_t c0 = glyph(font, 'C');
    if (!c0 && !text.empty()) c0 = glyph(font, text[0]);
    const float cell = c0 ? guest::rd<float>(c0 + 0x10) : guest::rd<float>(font + 0x420);
    if (cell <= 0 || t2w <= 0 || t2h <= 0) return;
    const float k = letters / cell;  // GS pixels per texel
    // (the glyph table's texels are the decoded image's: the padding to powers of two only lies right and below)
    std::array<std::uint32_t, kHeader + kMaxGlyphs * kGlyphWords> p{};
    float pen = 0, right = 0;
    std::uint32_t n = 0;
    for (const char c : text) {
        const std::uint32_t g = glyph(font, c);
        if (c == ' ') {  // a space: only its advance (its glyph's texels drew a stray line)
            pen += g ? guest::rd<float>(g + 0x14) * k : cell * k * 0.4f;
            continue;
        }
        if (!g || n == kMaxGlyphs) continue;
        const float u = guest::rd<float>(g + 0x4), v = guest::rd<float>(g + 0x8), w = guest::rd<float>(g + 0xC), h = guest::rd<float>(g + 0x10);
        // RenderCharacter: w x h texels from half a texel in, on a quad of w x h at the text's scale
        const float rect[8] = {pen, 0.0f, w * k, h * k, u + 0.5f, v + 0.5f, w, h};
        for (int i = 0; i < 8; ++i) p[kHeader + n * kGlyphWords + i] = std::bit_cast<std::uint32_t>(rect[i]);
        right = std::max(right, pen + w * k);
        pen += guest::rd<float>(g + 0x14) * k;
        ++n;
    }
    if (!n) return;
    const float across = scale_across(dp), rows = scale_rows(dp);  // a halved (interlaced) read-out shows each surface row twice
    const float height = cell * k + 2.0f;  // (the shadow below)
    if (centre) gx -= right / 2, gy -= cell * k / 2;
    p[0] = static_cast<std::uint32_t>(std::max(0.0f, gx) * across), p[1] = static_cast<std::uint32_t>(std::max(0.0f, gy) * rows);
    p[2] = static_cast<std::uint32_t>((right + 2.0f) * across), p[3] = static_cast<std::uint32_t>(height * rows);
    p[4] = dp[4], p[5] = dp[5], p[6] = dp[6], p[7] = n, p[8] = s.font_w, p[9] = s.font_h;
    p[10] = std::bit_cast<std::uint32_t>(across), p[11] = std::bit_cast<std::uint32_t>(rows);
    p[14] = tint;
    dispatch(s, slot, device, queue, enc, picture, s.font, p);
}

// a filled rectangle (GS pixels of the picture), blended by the colour's alpha (RGBA8: r in the low byte)
void draw_rect(State &s, int slot, WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp,
               float x, float y, float w, float h, std::uint32_t rgba) {
    if (w <= 0 || h <= 0) return;
    const float across = scale_across(dp), rows = scale_rows(dp);
    std::array<std::uint32_t, kHeader + kMaxGlyphs * kGlyphWords> p{};
    p[0] = static_cast<std::uint32_t>(std::max(0.0f, x) * across), p[1] = static_cast<std::uint32_t>(std::max(0.0f, y) * rows);
    p[2] = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(w * across)), p[3] = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(h * rows));
    p[4] = dp[4], p[5] = dp[5], p[6] = dp[6], p[7] = 0, p[12] = rgba;
    dispatch(s, slot, device, queue, enc, picture, s.params[slot], p);
}

// a line (GS pixels of the picture), `width` GS pixels thick
void draw_line(State &s, int slot, WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp,
               float x0, float y0, float x1, float y1, float width, std::uint32_t rgba) {
    const float across = scale_across(dp), rows = scale_rows(dp);
    const float w = static_cast<float>(dp[4]) / across, h = static_cast<float>(dp[5]) / rows;
    const float lx = std::max(0.0f, std::min(x0, x1) - width), ly = std::max(0.0f, std::min(y0, y1) - width);
    const float hx = std::min(w, std::max(x0, x1) + width), hy = std::min(h, std::max(y0, y1) + width);
    if (hx <= lx || hy <= ly) return;
    std::array<std::uint32_t, kHeader + kMaxGlyphs * kGlyphWords> p{};
    p[0] = static_cast<std::uint32_t>(lx * across), p[1] = static_cast<std::uint32_t>(ly * rows);
    p[2] = static_cast<std::uint32_t>((hx - lx) * across) + 1, p[3] = static_cast<std::uint32_t>((hy - ly) * rows) + 1;
    p[4] = dp[4], p[5] = dp[5], p[6] = dp[6], p[7] = 0, p[12] = rgba, p[13] = 1;
    p[10] = std::bit_cast<std::uint32_t>(across), p[11] = std::bit_cast<std::uint32_t>(rows);
    const float f[5] = {width, x0 - lx, y0 - ly, x1 - lx, y1 - ly};
    for (int i = 0; i < 5; ++i) p[16 + i] = std::bit_cast<std::uint32_t>(f[i]);
    dispatch(s, slot, device, queue, enc, picture, s.params[slot], p);
}

// the track editor's overlay (set_editor): picture GS pixels w x h
void draw_editor(State &s, WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp,
                 const Editor &e) {
    const float w = static_cast<float>(dp[4]) / scale_across(dp), h = static_cast<float>(dp[5]) / scale_rows(dp);
    int slot = kFirstEditorSlot;
    const auto rect = [&](float x, float y, float rw, float rh, std::uint32_t rgba) {
        if (slot < kSlots) draw_rect(s, slot++, device, queue, enc, picture, dp, x, y, rw, rh, rgba);
    };
    // the picked piece's box (Minecraft's: thin dark lines)
    for (const std::array<float, 4> &l : e.lines)
        if (slot < kSlots)
            draw_line(s, slot++, device, queue, enc, picture, dp, l[0] - origin_x(dp), l[1] - origin_y(dp),
                      l[2] - origin_x(dp), l[3] - origin_y(dp), 1.5f, 0xD0000000u);
    // the crosshair: two bars, a dark outline under each
    const auto crosshair = [&] {
        const std::uint32_t ink = e.aimed ? 0xFF30E0FFu : 0xFFFFFFFFu;
        const float cx = w / 2, cy = h / 2, arm = 7, t = 0.5f, o = 0.5f;  // (the lead: half as thick: 1 GS pixel, a half-pixel outline)
        rect(cx - arm - o, cy - t - o, 2 * arm + 2 * o, 2 * t + 2 * o, 0x90000000u);
        rect(cx - t - o, cy - arm - o, 2 * t + 2 * o, 2 * arm + 2 * o, 0x90000000u);
        rect(cx - arm, cy - t, 2 * arm, 2 * t, ink);
        rect(cx - t, cy - arm, 2 * t, 2 * arm, ink);
    };
    if (e.tools.empty()) {  // (the race's line alone: track_editor.cpp, outside edit mode)
        if (e.cross) crosshair();
        std::string letters = e.info + e.help;
        const std::uint32_t font = pick_font(letters.c_str());
        if (!font || !load_font(s, device, queue, font)) return;
        if (!e.help.empty()) draw_text(s, slot++, device, queue, enc, picture, dp, font, e.help, 10, w / 2, 14, true);
        if (!e.info.empty()) draw_text(s, slot++, device, queue, enc, picture, dp, font, e.info, 14, w / 2, h / 2 - 40, true);
        return;
    }
    crosshair();
    // the hotbar: one box per tool along the bottom, the chosen one lit
    const int n = static_cast<int>(e.tools.size());
    const float gap = 4, bh = 20;
    const float bw = std::min(64.0f, (w - 24 - gap * static_cast<float>(std::max(0, n - 1))) / static_cast<float>(std::max(1, n)));  // (more tools: narrower boxes)
    const float total = static_cast<float>(n) * bw + static_cast<float>(std::max(0, n - 1)) * gap;
    const float x0 = (w - total) / 2, y0 = h - bh - 14;
    std::string letters = e.info + e.help;
    for (const std::string &tool : e.tools) letters += tool;
    const std::uint32_t font = pick_font(letters.c_str());
    const bool text = font && load_font(s, device, queue, font);
    for (int i = 0; i < n; ++i) {
        const float x = x0 + static_cast<float>(i) * (bw + gap);
        if (i == e.tool) rect(x - 2, y0 - 2, bw + 4, bh + 4, 0xFF30E0FFu);
        rect(x, y0, bw, bh, i == e.tool ? 0xE0303030u : 0xA0000000u);
    }
    if (!text) return;
    for (int i = 0; i < n && slot < kSlots; ++i)
        draw_text(s, slot++, device, queue, enc, picture, dp, font, e.tools[static_cast<std::size_t>(i)], bw < 60 ? 8 : 9,
                  x0 + static_cast<float>(i) * (bw + gap) + bw / 2, y0 + bh / 2, true);
    if (!e.info.empty() && slot < kSlots) draw_text(s, slot++, device, queue, enc, picture, dp, font, e.info, 9, w / 2, y0 - 14, true);
    if (e.picker) {  // the item picker: a dark panel on the left, the category over its rows, the lit row on yellow
        const float px = 12, py = 36, pw = 200, row = 13, ph = 30 + row * static_cast<float>(std::max<std::size_t>(e.picker_rows.size(), 1)) + 16;
        rect(px, py, pw, ph, 0xC0000000u);
        rect(px, py, pw, 18, 0xE0303030u);
        if (e.picker_lit >= 0)
            rect(px + 2, py + 22 + row * static_cast<float>(e.picker_lit), pw - 4, row - 1, 0xC030C8E8u);
        std::string picker_letters = e.picker_title + e.picker_count;
        for (const std::string &r : e.picker_rows) picker_letters += r;
        const std::uint32_t pfont = pick_font(picker_letters.c_str());
        if (pfont && load_font(s, device, queue, pfont)) {
            if (slot < kSlots) draw_text(s, slot++, device, queue, enc, picture, dp, pfont, e.picker_title, 9, px + pw / 2, py + 9, true);
            for (std::size_t k = 0; k < e.picker_rows.size() && slot < kSlots; ++k)
                draw_text(s, slot++, device, queue, enc, picture, dp, pfont, e.picker_rows[k], 8, px + 8, py + 22 + row * static_cast<float>(k) + 1, false);
            if (slot < kSlots) draw_text(s, slot++, device, queue, enc, picture, dp, pfont, e.picker_count, 7, px + pw / 2, py + ph - 8, true);
        }
    }
    if (!e.help.empty() && slot < kSlots) draw_text(s, slot++, device, queue, enc, picture, dp, font, e.help, 8, w / 2, 14, true);
}

void draw_panel(State &s, WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp,
                const Panel &p) {
    const float w = static_cast<float>(dp[4]) / scale_across(dp), h = static_cast<float>(dp[5]) / scale_rows(dp);
    int slot = kFirstEditorSlot;
    const float k = p.scale > 0.0f ? p.scale : 1.0f;
    const float row = 13 * k, pw = std::min(w - 24, 300.0f * k), ph = 22 * k + row * static_cast<float>(std::max<std::size_t>(p.rows.size(), 1)) + 30 * k;
    const float px = (w - pw) / 2, py = std::max(8.0f, (h - ph) / 2);
    draw_rect(s, slot++, device, queue, enc, picture, dp, px, py, pw, ph, 0xF4000000u);
    draw_rect(s, slot++, device, queue, enc, picture, dp, px, py, pw, 18 * k, 0xF0303030u);
    if (p.lit >= 0) draw_rect(s, slot++, device, queue, enc, picture, dp, px + 2, py + 21 * k + row * static_cast<float>(p.lit), pw - 4, row - 1, 0xC030C8E8u);
    std::string letters = p.title + p.help + p.help2;
    for (const std::string &r : p.rows) letters += r;
    for (const std::string &v : p.values) letters += v;
    // the font is picked by the letters and digits only: a sign no font has ('%', '=') would leave the panel without text
    // (the lead's black panel, 2026-11-25); draw_text skips a glyph the font lacks
    std::string plain;
    for (const char c : letters)
        if (std::isalnum(static_cast<unsigned char>(c)) && plain.find(c) == std::string::npos) plain += c;
    const std::uint32_t font = pick_font(plain.c_str());
    if (!font || !load_font(s, device, queue, font)) return;
    draw_text(s, slot++, device, queue, enc, picture, dp, font, p.title, 9 * k, px + pw / 2, py + 9 * k, true);
    for (std::size_t i = 0; i < p.rows.size() && slot < kSlots - 3; ++i) {
        const float y = py + 21 * k + row * static_cast<float>(i) + k;
        draw_text(s, slot++, device, queue, enc, picture, dp, font, p.rows[i], 8 * k, px + 8 * k, y, false);
        if (i < p.values.size()) draw_text(s, slot++, device, queue, enc, picture, dp, font, p.values[i], 8 * k, px + pw * (k > 1.0f ? 0.5f : 0.72f), y, false);  // (a larger panel: longer values, the tracks' names)
    }
    if (slot < kSlots) draw_text(s, slot++, device, queue, enc, picture, dp, font, p.help, 7 * k, px + pw / 2, py + ph - 19 * k, true);
    if (slot < kSlots) draw_text(s, slot++, device, queue, enc, picture, dp, font, p.help2, 7 * k, px + pw / 2, py + ph - 9 * k, true);
}

void dispatch(State &s, int slot, WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, WGPUBuffer source,
              std::array<std::uint32_t, kHeader + kMaxGlyphs * kGlyphWords> &p) {
    wgpuQueueWriteBuffer(queue, s.params[slot], 0, p.data(), p.size() * 4);
    WGPUBindGroupEntry be[3] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    be[0].binding = 0, be[0].buffer = picture, be[0].size = WGPU_WHOLE_SIZE;
    be[1].binding = 1, be[1].buffer = s.params[slot], be[1].size = WGPU_WHOLE_SIZE;
    be[2].binding = 2, be[2].buffer = source, be[2].size = WGPU_WHOLE_SIZE;
    WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bgd.layout = s.layout, bgd.entryCount = 3, bgd.entries = be;
    WGPUBindGroup group = wgpuDeviceCreateBindGroup(device, &bgd);
    WGPUComputePassEncoder cp = wgpuCommandEncoderBeginComputePass(enc, nullptr);
    wgpuComputePassEncoderSetPipeline(cp, s.pipeline);
    wgpuComputePassEncoderSetBindGroup(cp, 0, group, 0, nullptr);
    wgpuComputePassEncoderDispatchWorkgroups(cp, (p[2] + 7) / 8, (p[3] + 7) / 8, 1);
    wgpuComputePassEncoderEnd(cp);
    wgpuComputePassEncoderRelease(cp);
    wgpuBindGroupRelease(group);
}

}  // namespace

void set_picture(const std::string &file, float x, float y, float w, float h) {
    std::lock_guard<std::mutex> hold(g_picture.lock);
    g_picture.file = file, g_picture.x = x, g_picture.y = y, g_picture.w = w, g_picture.h = h;
    g_picture.when = std::chrono::steady_clock::now();
}

struct {
    std::mutex lock;
    Editor editor;
    std::chrono::steady_clock::time_point when{};
} g_editor;

void set_editor(const Editor &e) {
    std::lock_guard<std::mutex> hold(g_editor.lock);
    g_editor.editor = e;
    g_editor.when = std::chrono::steady_clock::now();
}

struct {
    std::mutex lock;
    Panel panel;
    std::chrono::steady_clock::time_point when{};
} g_panel;

void set_panel(const Panel &p) {
    std::lock_guard<std::mutex> hold(g_panel.lock);
    g_panel.panel = p;
    g_panel.when = std::chrono::steady_clock::now();
}

struct {
    std::mutex lock;
    std::vector<Tag> tags;
    std::chrono::steady_clock::time_point when{};
} g_tags;
void set_tags(const std::vector<Tag> &tags) {
    std::lock_guard<std::mutex> hold(g_tags.lock);
    g_tags.tags = tags, g_tags.when = std::chrono::steady_clock::now();
}

void set_marks(const std::vector<Mark> &marks) {
    std::lock_guard<std::mutex> hold(g_marks.lock);
    g_marks.marks = marks;
    g_marks.when = std::chrono::steady_clock::now();
}

void encode(WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp) {
    if (!native::modern_mode::on() || !picture) return;
    static State s;
    static bool made = make(s, device);
    if (!made) return;
    std::vector<Mark> marks;
    {
        std::lock_guard<std::mutex> hold(g_marks.lock);
        if (std::chrono::steady_clock::now() - g_marks.when < std::chrono::milliseconds(200)) marks = g_marks.marks;
    }
    if (!marks.empty()) {
        std::string letters;
        for (const Mark &m : marks) letters += m.text;
        if (const std::uint32_t font = pick_font(letters.c_str()); font && load_font(s, device, queue, font)) {
            int slot = 1;
            for (const Mark &m : marks) {
                if (slot >= 1 + kMaxMarks) break;  // (then the picture's slot)
                draw_text(s, slot++, device, queue, enc, picture, dp, font, m.text, m.height, m.x - origin_x(dp), m.y - origin_y(dp), true);
            }
        }
    }
    {  // LAN play's name tags (in the editor's slots: never both), then nothing else of a race's (the handling label)
        std::vector<Tag> tags;
        {
            std::lock_guard<std::mutex> hold(g_tags.lock);
            if (std::chrono::steady_clock::now() - g_tags.when < std::chrono::milliseconds(200)) tags = g_tags.tags;
        }
        if (!tags.empty()) {
            // (the font by the letters and digits the tags need, as the panel's: the players' real names since the lobby, lan_menu.cpp)
            std::string plain = "PLAYERpausedgone1234";
            for (const Tag &t : tags)
                for (const char ch : t.text)
                    if (std::isalnum(static_cast<unsigned char>(ch)) && plain.find(ch) == std::string::npos) plain += ch;
            std::uint32_t font = pick_font(plain.c_str());
            if (!font) font = pick_font("PLAYERpausedgone1234");
            if (font && load_font(s, device, queue, font)) {
                int slot = kFirstEditorSlot;
                for (const Tag &t : tags) {
                    if (slot >= kFirstEditorSlot + kMaxTags) break;
                    draw_text(s, slot++, device, queue, enc, picture, dp, font, t.text, t.height, t.x - origin_x(dp), t.y - origin_y(dp), t.centre, t.colour);
                }
            }
            return;
        }
    }
    {
        std::string file;
        float x = 0, y = 0, w = 0, h = 0;
        {
            std::lock_guard<std::mutex> hold(g_picture.lock);
            if (std::chrono::steady_clock::now() - g_picture.when < std::chrono::milliseconds(200))
                file = g_picture.file, x = g_picture.x, y = g_picture.y, w = g_picture.w, h = g_picture.h;
        }
        if (!file.empty() && load_picture(s, device, queue, file))
            draw_picture(s, 1 + kMaxMarks, device, queue, enc, picture, dp, x - origin_x(dp), y - origin_y(dp), w, h);
    }
    {
        Panel panel;
        bool on = false;
        {
            std::lock_guard<std::mutex> hold(g_panel.lock);
            if (std::chrono::steady_clock::now() - g_panel.when < std::chrono::milliseconds(200)) panel = g_panel.panel, on = true;
        }
        if (on) {
            draw_panel(s, device, queue, enc, picture, dp, panel);
            return;
        }
    }
    {
        Editor editor;
        bool on = false;
        {
            std::lock_guard<std::mutex> hold(g_editor.lock);
            if (std::chrono::steady_clock::now() - g_editor.when < std::chrono::milliseconds(200)) editor = g_editor.editor, on = true;
        }
        if (on) {
            draw_editor(s, device, queue, enc, picture, dp, editor);
            return;  // (no handling label while editing)
        }
    }
    if (native::release_build()) return;  // (cut 4, RELEASE_CUTS.md: no handling label in the release)
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_number());
    if (!player) return;  // not in a race
    const std::uint32_t font = pick_font();
    if (!font || !load_font(s, device, queue, font)) return;
    const std::string text = word(player);
    static const float letters = [] { const char *v = std::getenv("NFS_LABEL_HEIGHT"); return v ? std::max(4.0f, std::strtof(v, nullptr)) : 10.0f; }();
    const float across = scale_across(dp);
    // the mirror's rectangle (frame buffer GS pixels), or a place above the middle of the picture's top edge
    std::int32_t mx = static_cast<std::int32_t>(static_cast<float>(dp[4]) / across / 2) + 64, my = 8, mh = 0;
    const std::int32_t id = guest::rd<std::int32_t>(player + kRearViewId);
    if (id >= 0 && id < 10)
        if (const std::uint32_t target = guest::rd<std::uint32_t>(kEViews + static_cast<std::uint32_t>(id) * 0x80 + 0x30)) {
            const std::int32_t x = guest::rd<std::int32_t>(target + 0x14), y = guest::rd<std::int32_t>(target + 0x18);
            const std::int32_t w = guest::rd<std::int32_t>(target + 0x1C), h = guest::rd<std::int32_t>(target + 0x20);
            if (w > 0 && h > 0) mx = x + w + 4 - static_cast<std::int32_t>(origin_x(dp)), my = y - static_cast<std::int32_t>(origin_y(dp)), mh = h;
        }
    const std::uint32_t c0 = glyph(font, 'C');
    const float cell = c0 ? guest::rd<float>(c0 + 0x10) : guest::rd<float>(font + 0x420);
    const float height = letters + 2.0f;  // (the shadow below)
    (void)cell;
    const std::int32_t gy = my + std::max(0, static_cast<std::int32_t>((static_cast<float>(mh) - height) / 2));
    draw_text(s, 0, device, queue, enc, picture, dp, font, text, letters, static_cast<float>(std::max(0, mx)), static_cast<float>(std::max(0, gy)), false);
}

}  // namespace native::hud_label
