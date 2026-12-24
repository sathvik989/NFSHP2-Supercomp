// The save key (save_key.hpp). The icon is a PS2 save icon: u32 id 0x00010000, shapes (1), texture type (7: plain), scale, vertices (1,176: 392 triangles); per
// vertex x y z w, the normal's x y z w (int16 / 4096), u v (int16 / 4096), a colour (RGBA8): 24 bytes; a one-frame animation; the texture, the file's last
// 32,768 bytes: 128 x 128 RGB5551. It stands in NFSHP2/ZZDATA.BIN under the name's hash (ZDIR.BIN: hash, sector, bytes).
//
// A thread draws one turn of it once, when the first picture is shown: kTurns small pictures, and the digits 1 .. 4. A frame then only blends one over the
// picture: a compute pass of some 130 x 130 pixels, none when nothing is saved.

#include "save_key.hpp"
#include "save_file.hpp"

#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace native::save_key {
namespace {

using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

constexpr int kSide = 288, kTurns = 64, kDigits = 4, kPictures = kTurns + kDigits;
constexpr int kFine = 3;                       // samples a pixel, each way
constexpr double kTurnSeconds = 0.5;           // (the lead)
constexpr double kShownSeconds = 1.5, kFadeSeconds = 0.2;
constexpr float kHeight = 0.06f, kCorner = 2.5f * kHeight, kSafe = 0.05f, kOver = 0.16f;  // (the corner's key 2.5 times the menu's: the lead, 2026-12-17)  // of the screen's height; the safe area's margin
constexpr std::uint32_t kIconHash = 0x5986D8A5u, kIconBytes = 61048u;  // bStringHash("NFS6.ICO")
constexpr std::uint32_t kTexture = 128 * 128 * 2, kVertex = 24, kHead = 20;

std::atomic<std::int64_t> g_shown{0}, g_slots{0};  // when (steady clock, ns); 0: never
std::atomic<unsigned> g_slots_what{0};             // the slot | filled << 8
std::int64_t now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }

std::uint32_t le32(const std::uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<std::uint32_t>(p[3]) << 24; }

// --- the disc ---
Bytes read_at(std::ifstream &f, std::uint64_t at, std::size_t n) {
    Bytes b(n);
    f.seekg(static_cast<std::streamoff>(at));
    if (!f.read(reinterpret_cast<char *>(b.data()), static_cast<std::streamsize>(n))) b.clear(), f.clear();
    return b;
}
// a name in an ISO 9660 folder (its first sector and bytes): where it is
bool find(std::ifstream &f, std::uint32_t sector, std::uint32_t bytes, const std::string &name, std::uint32_t *at, std::uint32_t *size) {
    const Bytes d = read_at(f, sector * 2048ull, std::min(bytes, 1u << 20));
    for (std::size_t i = 0; i + 34 < d.size();) {
        const std::size_t len = d[i];
        if (!len) {
            i = (i / 2048 + 1) * 2048;
            continue;
        }
        const std::size_t n = d[i + 32];
        if (i + 33 + n > d.size()) break;
        std::string s(reinterpret_cast<const char *>(&d[i + 33]), n);
        s.resize(std::min(s.size(), s.find(';')));
        if (s == name) return *at = le32(&d[i + 2]), *size = le32(&d[i + 10]), true;
        i += len;
    }
    return false;
}
Bytes icon() {
    std::ifstream f(ps2::g_options.disc_path, std::ios::binary);
    if (!f) return {};
    const Bytes volume = read_at(f, 16 * 2048, 2048);
    std::uint32_t at = 0, size = 0, data = 0, data_size = 0;
    if (volume.empty() || !find(f, le32(&volume[158]), le32(&volume[166]), "NFSHP2", &at, &size)) return {};
    const std::uint32_t folder = at, folder_size = size;
    if (!find(f, folder, folder_size, "ZDIR.BIN", &at, &size) || !find(f, folder, folder_size, "ZZDATA.BIN", &data, &data_size)) return {};
    const Bytes index = read_at(f, at * 2048ull, std::min(size, 1u << 20));
    for (std::size_t i = 0; i + 12 <= index.size(); i += 12)
        if (le32(&index[i]) == kIconHash && le32(&index[i + 8]) == kIconBytes) return read_at(f, (static_cast<std::uint64_t>(data) + le32(&index[i + 4])) * 2048ull, kIconBytes);
    return {};
}

// --- the pictures (RGBA8, not multiplied by alpha) ---
struct V { float x, y, z, nx, ny, nz, u, v; std::array<float, 3> c; };

void draw_turn(const std::vector<V> &model, const std::uint8_t *texture, float angle, std::uint32_t *out) {
    constexpr int n = kSide * kFine;
    std::vector<float> depth(static_cast<std::size_t>(n) * n, -1e9f);
    std::vector<std::array<float, 3>> colour(depth.size());
    const float cs = std::cos(angle), sn = std::sin(angle);
    for (std::size_t t = 0; t + 3 <= model.size(); t += 3) {
        float sx[3], sy[3], sz[3], light[3];
        for (int k = 0; k < 3; ++k) {
            const V &v = model[t + static_cast<std::size_t>(k)];
            sx[k] = (0.5f + 0.5f * (v.x * cs + v.z * sn)) * n, sy[k] = (0.5f + 0.5f * v.y) * n, sz[k] = v.x * sn - v.z * cs;  // (its near side is -z)
            const float nx = v.nx * cs + v.nz * sn, nz = v.nx * sn - v.nz * cs;
            const float d = std::abs(nx * -0.4f + v.ny * -0.55f + nz * 0.73f);  // (one lamp, up and to the left, seen from both sides)
            light[k] = 0.45f + 0.6f * d + 0.5f * std::pow(d, 12.0f);
        }
        const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
        if (std::abs(area) < 1e-6f) continue;
        const int x0 = std::max(0, static_cast<int>(std::min({sx[0], sx[1], sx[2]}))), x1 = std::min(n - 1, static_cast<int>(std::max({sx[0], sx[1], sx[2]})) + 1);
        const int y0 = std::max(0, static_cast<int>(std::min({sy[0], sy[1], sy[2]}))), y1 = std::min(n - 1, static_cast<int>(std::max({sy[0], sy[1], sy[2]})) + 1);
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float px = static_cast<float>(x) + 0.5f, py = static_cast<float>(y) + 0.5f;
                const float b = ((px - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (py - sy[0])) / area;
                const float c = ((sx[1] - sx[0]) * (py - sy[0]) - (px - sx[0]) * (sy[1] - sy[0])) / area;
                const float a = 1 - b - c;
                if (a < 0 || b < 0 || c < 0) continue;
                const float z = a * sz[0] + b * sz[1] + c * sz[2];
                const std::size_t at = static_cast<std::size_t>(y) * n + static_cast<std::size_t>(x);
                if (z <= depth[at]) continue;
                depth[at] = z;
                const V *v = &model[t];
                const int tu = static_cast<int>((a * v[0].u + b * v[1].u + c * v[2].u) * 128.0f) & 127, tv = static_cast<int>((a * v[0].v + b * v[1].v + c * v[2].v) * 128.0f) & 127;
                const std::size_t texel = (static_cast<std::size_t>(tv) * 128 + static_cast<std::size_t>(tu)) * 2;
                const unsigned w = texture[texel] | texture[texel + 1] << 8;
                const float l = a * light[0] + b * light[1] + c * light[2];
                for (std::size_t k = 0; k < 3; ++k)
                    colour[at][k] = std::min(1.0f, static_cast<float>(w >> (5 * k) & 31u) / 31.0f * (a * v[0].c[k] + b * v[1].c[k] + c * v[2].c[k]) * l);
            }
    }
    for (int y = 0; y < kSide; ++y)
        for (int x = 0; x < kSide; ++x) {
            float sum[3] = {}, hits = 0;
            for (int j = 0; j < kFine; ++j)
                for (int i = 0; i < kFine; ++i) {
                    const std::size_t at = static_cast<std::size_t>(y * kFine + j) * n + static_cast<std::size_t>(x * kFine + i);
                    if (depth[at] < -1e8f) continue;
                    ++hits;
                    for (std::size_t k = 0; k < 3; ++k) sum[k] += colour[at][k];
                }
            if (hits == 0) continue;
            std::uint32_t v = static_cast<std::uint32_t>(hits / (kFine * kFine) * 255.0f) << 24;
            for (std::uint32_t k = 0; k < 3; ++k) v |= static_cast<std::uint32_t>(sum[k] / hits * 255.0f) << (8 * k);
            out[y * kSide + x] = v;
        }
}
// 1 .. 4 in plain strokes, white on a dark edge
void draw_digit(int digit, std::uint32_t *out) {
    using Line = std::array<float, 4>;
    static const std::vector<Line> kLines[4] = {
        {{.38f, .3f, .52f, .18f}, {.52f, .18f, .52f, .82f}},
        {{.32f, .3f, .42f, .18f}, {.42f, .18f, .58f, .18f}, {.58f, .18f, .67f, .3f}, {.67f, .3f, .64f, .46f}, {.64f, .46f, .32f, .82f}, {.32f, .82f, .69f, .82f}},
        {{.32f, .18f, .66f, .18f}, {.66f, .18f, .48f, .44f}, {.48f, .44f, .64f, .52f}, {.64f, .52f, .66f, .68f}, {.66f, .68f, .54f, .82f}, {.54f, .82f, .32f, .78f}},
        {{.56f, .18f, .3f, .62f}, {.3f, .62f, .72f, .62f}, {.58f, .44f, .58f, .82f}}};
    for (int y = 0; y < kSide; ++y)
        for (int x = 0; x < kSide; ++x) {
            const float px = (static_cast<float>(x) + 0.5f) / kSide, py = (static_cast<float>(y) + 0.5f) / kSide;
            float d = 9;
            for (const Line &l : kLines[digit]) {
                const float vx = l[2] - l[0], vy = l[3] - l[1], t = std::clamp(((px - l[0]) * vx + (py - l[1]) * vy) / (vx * vx + vy * vy), 0.0f, 1.0f);
                d = std::min(d, std::hypot(px - l[0] - vx * t, py - l[1] - vy * t));
            }
            const auto edge = [&](float r) { return std::clamp((r - d) * kSide * 0.7f + 0.5f, 0.0f, 1.0f); };
            const float a = edge(0.1f), white = edge(0.055f);
            const std::uint32_t c = static_cast<std::uint32_t>(white * 235.0f);
            out[y * kSide + x] = static_cast<std::uint32_t>(a * 255.0f) << 24 | c << 16 | c << 8 | c;
        }
}

std::vector<std::uint32_t> g_pictures;
std::atomic<bool> g_ready{false};

void draw_all() {
    const Bytes f = icon();
    if (f.size() != kIconBytes || le32(f.data()) != 0x00010000u) {
        std::fprintf(stderr, "[save] no NFS6.ICO on the disc: saves are made without the key\n");
        return;
    }
    const std::size_t count = le32(&f[16]);
    if (kHead + count * kVertex + kTexture > f.size()) return;
    std::vector<V> model(count / 3 * 3);
    float low[3] = {1e9f, 1e9f, 1e9f}, high[3] = {-1e9f, -1e9f, -1e9f};
    for (std::size_t i = 0; i < model.size(); ++i) {
        const std::uint8_t *p = &f[kHead + i * kVertex];
        const auto s = [&](int k) { return static_cast<float>(static_cast<std::int16_t>(p[k * 2] | p[k * 2 + 1] << 8)) / 4096.0f; };
        model[i] = {s(0), s(1), s(2), s(4), s(5), s(6), s(8), s(9), {static_cast<float>(p[20]) / 128.0f, static_cast<float>(p[21]) / 128.0f, static_cast<float>(p[22]) / 128.0f}};
        for (float &c : model[i].c) c = std::min(c, 1.0f);
        const float at[3] = {model[i].x, model[i].y, model[i].z};
        for (int k = 0; k < 3; ++k) low[k] = std::min(low[k], at[k]), high[k] = std::max(high[k], at[k]);
    }
    float reach = 0;  // (the same size through the whole turn)
    const float mid[3] = {(low[0] + high[0]) / 2, (low[1] + high[1]) / 2, (low[2] + high[2]) / 2};
    for (V &v : model) v.x -= mid[0], v.y -= mid[1], v.z -= mid[2], reach = std::max({reach, std::abs(v.y), std::hypot(v.x, v.z)});
    for (V &v : model) v.x /= reach * 1.03f, v.y /= reach * 1.03f, v.z /= reach * 1.03f;
    g_pictures.assign(static_cast<std::size_t>(kPictures) * kSide * kSide, 0);
    const auto picture = [](int k) { return &g_pictures[static_cast<std::size_t>(k) * kSide * kSide]; };
    for (int k = 0; k < kTurns; ++k) draw_turn(model, &f[f.size() - kTexture], static_cast<float>(k) * 6.2831853f / kTurns, picture(k));
    for (int k = 0; k < kDigits; ++k) draw_digit(k, picture(kTurns + k));
    g_ready.store(true, std::memory_order_release);
}

constexpr char kShader[] = R"(
struct P { x: f32, y: f32, w: f32, h: f32, width: u32, rows: u32, at: u32, source: u32, side: u32, alpha: f32, grey: f32, how: u32 }
@group(0) @binding(0) var<storage, read_write> picture: array<u32>;
@group(0) @binding(1) var<storage, read> p: P;
@group(0) @binding(2) var<storage, read> key: array<u32>;
fn texel(x: i32, y: i32) -> vec4<f32> {
    let s = i32(p.side);
    if (x < 0 || y < 0 || x >= s || y >= s) { return vec4<f32>(0.0); }
    let v = key[p.source + u32(y * s + x)];
    let a = f32(v >> 24u) / 255.0;
    return vec4<f32>(vec3<f32>(f32(v & 255u), f32((v >> 8u) & 255u), f32((v >> 16u) & 255u)) / 255.0 * a, a);
}
@compute @workgroup_size(8, 8)
fn blend(@builtin(global_invocation_id) g: vec3<u32>) {
    let px = floor(p.x) + f32(g.x);
    let py = floor(p.y) + f32(g.y);
    if (px < 0.0 || py < 0.0 || px >= f32(p.width) || py >= f32(p.rows)) { return; }
    let q = (vec2<f32>(px + 0.5 - p.x, py + 0.5 - p.y) / vec2<f32>(p.w, p.h)) * f32(p.side) - 0.5;
    let i = vec2<i32>(floor(q));
    let f = fract(q);
    var c = mix(mix(texel(i.x, i.y), texel(i.x + 1, i.y), f.x), mix(texel(i.x, i.y + 1), texel(i.x + 1, i.y + 1), f.x), f.y);
    if (c.a <= 0.0) { return; }
    let l = dot(c.rgb, vec3<f32>(0.3, 0.59, 0.11));
    c = vec4<f32>(mix(c.rgb, vec3<f32>(l), p.grey), c.a) * p.alpha;
    let at = p.at + u32(py) * p.width + u32(px);
    let d = picture[at];
    if ((p.how & 8u) != 0u) {
        // (PS2_HDR: the picture here is HDR10 - 10 bits a channel, BT.2020, the PQ curve, as merge_shader.inc's display writes it. Written as 8-bit
        // words the key's alpha filled blue's top bits: a glowing blue key - the lead, 2026-12-20.) The key at the paper white, mixed in the curve's levels
        let e = c.rgb / max(c.a, 0.0001);
        let nits = pow(e, vec3<f32>(2.2)) * f32((p.how >> 8u) & 0xFFu) * 4.0;
        let wide = vec3<f32>(dot(nits, vec3<f32>(0.6274, 0.3293, 0.0433)), dot(nits, vec3<f32>(0.0691, 0.9195, 0.0114)), dot(nits, vec3<f32>(0.0164, 0.0880, 0.8956)));
        let y = pow(clamp(wide / 10000.0, vec3<f32>(0.0), vec3<f32>(1.0)), vec3<f32>(0.1593017578125));
        let q = pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3<f32>(78.84375));
        let below = vec3<f32>(f32(d & 1023u), f32((d >> 10u) & 1023u), f32((d >> 20u) & 1023u)) / 1023.0;
        let w = vec3<u32>(round(clamp(mix(below, q, c.a), vec3<f32>(0.0), vec3<f32>(1.0)) * 1023.0));
        picture[at] = w.x | (w.y << 10u) | (w.z << 20u) | 0xC0000000u;
        return;
    }
    let under = vec3<f32>(f32(d & 255u), f32((d >> 8u) & 255u), f32((d >> 16u) & 255u)) / 255.0;
    let o = vec3<u32>(round(clamp(under * (1.0 - c.a) + c.rgb, vec3<f32>(0.0), vec3<f32>(1.0)) * 255.0));
    picture[at] = o.x | (o.y << 8u) | (o.z << 16u) | 0xFF000000u;
}
)";
struct Params {
    float x, y, w, h;
    std::uint32_t width, rows, at, source, side;
    float alpha, grey;
    std::uint32_t how = 0;  // the picture's kind: the display's rp.at.z (bit 8: HDR10, bits 8 - 15 the paper white / 4)
};
constexpr int kDraws = 9;

struct State {
    WGPUComputePipeline pipeline = nullptr;
    WGPUBindGroupLayout layout = nullptr;
    WGPUBuffer params[kDraws] = {}, key = nullptr;
};
bool make(State &s, WGPUDevice device, WGPUQueue queue) {
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = {kShader, WGPU_STRLEN};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &md);
    WGPUBindGroupLayoutEntry e[3] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    for (std::uint32_t k = 0; k < 3; ++k) e[k].binding = k, e[k].visibility = WGPUShaderStage_Compute, e[k].buffer.type = k ? WGPUBufferBindingType_ReadOnlyStorage : WGPUBufferBindingType_Storage;
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 3, ld.entries = e;
    s.layout = wgpuDeviceCreateBindGroupLayout(device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1, pld.bindGroupLayouts = &s.layout;
    WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(device, &pld);
    WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    cd.layout = pl, cd.compute.module = module, cd.compute.entryPoint = {"blend", WGPU_STRLEN};
    s.pipeline = wgpuDeviceCreateComputePipeline(device, &cd);
    wgpuPipelineLayoutRelease(pl);
    wgpuShaderModuleRelease(module);
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
    bd.size = sizeof(Params);
    for (WGPUBuffer &b : s.params) b = wgpuDeviceCreateBuffer(device, &bd);
    bd.size = g_pictures.size() * 4;
    s.key = wgpuDeviceCreateBuffer(device, &bd);
    if (!s.pipeline || !s.key) return false;
    wgpuQueueWriteBuffer(queue, s.key, 0, g_pictures.data(), g_pictures.size() * 4);
    g_pictures = {};
    return true;
}

}  // namespace

std::atomic<bool> g_asked{false}; std::atomic<std::int64_t> g_until{0};  // (a save whose key has not been on a picture yet: its time runs from the first one, so a load does not hide it)
void show() { g_asked.store(true); }
std::atomic<std::int64_t> g_centre{0};
void show_centre_for(double seconds) { g_centre.store(now_ns() + static_cast<std::int64_t>(seconds * 1e9)); }
void show_for(double seconds) { g_until.store(now_ns() + static_cast<std::int64_t>(seconds * 1e9)); }
void slots(int current, unsigned filled) { g_slots_what.store(static_cast<unsigned>(current) | filled << 8), g_slots.store(now_ns()); }

void encode(WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp) {
    if (!picture) return;
    static const bool started = (std::thread(draw_all).detach(), true);  // (the first picture: long before the first save)
    (void)started;
    const std::int64_t now = now_ns(), menu = g_slots.load();
    if (g_ready.load(std::memory_order_acquire) && g_asked.exchange(false)) g_shown.store(now);
    const std::int64_t shown = g_shown.load();
    static double centre = 0;
    const bool wanted = (shown && static_cast<double>(now - shown) * 1e-9 < kShownSeconds) || now < g_until.load() || native::save_file::key_held();
    static double bright = 0;
    static std::int64_t before = now;
    bright = std::clamp(bright + (wanted ? 1 : -1) * std::min(static_cast<double>(now - before) * 1e-9, 0.1) / kFadeSeconds, 0.0, 1.0);
    centre = std::clamp(centre + (now < g_centre.load() ? 1 : -1) * std::min(static_cast<double>(now - before) * 1e-9, 0.1) / kFadeSeconds, 0.0, 1.0);
    before = now;
    const bool saving = bright > 0 || centre > 0, choosing = menu && now - menu < 200'000'000;
    if ((!saving && !choosing) || !g_ready.load(std::memory_order_acquire)) return;
    static State s;
    static const bool made = make(s, device, queue);
    if (!made || !dp[4] || !dp[5]) return;
    // the picture is shown at the screen's shape, whatever its own pixels are
    const float width = static_cast<float>(dp[4]), rows = static_cast<float>(dp[5]), narrow = width / rows / ps2::screen_aspect();
    const float high = kHeight * rows, wide = high * narrow;
    const int turn = static_cast<int>(std::fmod(static_cast<double>(now) * 1e-9, kTurnSeconds) / kTurnSeconds * kTurns) % kTurns;
    int n = 0;
    const auto draw = [&](int which, float x, float y, float w, float h, float alpha, float grey) {
        if (n == kDraws) return;
        const Params p{x, y, w, h, dp[4], dp[5], dp[6], static_cast<std::uint32_t>(which) * kSide * kSide, kSide, alpha, grey, dp[2]};
        wgpuQueueWriteBuffer(queue, s.params[n], 0, &p, sizeof p);
        WGPUBindGroupEntry e[3] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
        const WGPUBuffer buffers[3] = {picture, s.params[n], s.key};
        for (std::uint32_t k = 0; k < 3; ++k) e[k].binding = k, e[k].buffer = buffers[k], e[k].size = WGPU_WHOLE_SIZE;
        WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bd.layout = s.layout, bd.entryCount = 3, bd.entries = e;
        WGPUBindGroup group = wgpuDeviceCreateBindGroup(device, &bd);
        WGPUComputePassEncoder cp = wgpuCommandEncoderBeginComputePass(enc, nullptr);
        wgpuComputePassEncoderSetPipeline(cp, s.pipeline);
        wgpuComputePassEncoderSetBindGroup(cp, 0, group, 0, nullptr);
        wgpuComputePassEncoderDispatchWorkgroups(cp, (static_cast<std::uint32_t>(w) + 9) / 8, (static_cast<std::uint32_t>(h) + 9) / 8, 1);
        wgpuComputePassEncoderEnd(cp);
        wgpuComputePassEncoderRelease(cp);
        wgpuBindGroupRelease(group);
        ++n;
    };
    if (choosing) {  // a row under the menu's box
        const unsigned what = g_slots_what.load();
        const int current = static_cast<int>(what & 0xFFu);
        const float step = 0.075f * width, y = 0.63f * rows, big = high * 1.3f;
        for (int k = 0; k < 4; ++k) {
            const bool lit = k + 1 == current, full = (what >> (8 + k) & 1u) != 0;
            const float size = lit ? big : high, x = 0.5f * width + static_cast<float>(k) * step;
            draw(lit ? turn : 0, x - size * narrow / 2, y - size / 2, size * narrow, size, full ? 1.0f : lit ? 0.55f : 0.25f, full ? 0.0f : 1.0f);
            draw(kTurns + k, x + 0.2f * wide, y + 0.1f * high, wide * 0.6f, high * 0.6f, lit ? 1.0f : 0.6f, 0.0f);
        }
    }
    if (centre > 0) {  // (twice the corner's, under the screen's words)
        const float tall = 2.0f * kCorner * rows;
        draw(turn, 0.5f * (width - tall * narrow), 0.62f * rows - 0.5f * tall, tall * narrow, tall, static_cast<float>(centre), 0.0f);
    }
    if (bright > 0) {
        const float tall = kCorner * rows;
        draw(turn, width - tall * narrow - kSafe * rows * narrow, rows - tall - kOver * rows, tall * narrow, tall, static_cast<float>(bright), 0.0f);  // (bottom right, over the buttons' help: the lead, 2026-12-18)
    }
}

}  // namespace native::save_key
