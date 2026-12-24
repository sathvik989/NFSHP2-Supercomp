#include "native_frame.hpp"

#include "gpu_renderer.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"
#include "solid_geometry.hpp"
#include "texture_decode.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2 {
std::uint64_t frame_count();
}

namespace native {

namespace {

constexpr std::uint32_t kCurrentStuffView = game::CurrentStuffView;  // eView *CurrentStuffView (debuginfo/globals.h)
constexpr int kWidth = 512, kHeight = 448;  // the game's frame; GS window at 2048 - 256, 2048 - 224
// WorldScreenMatrix = WorldClip x ClipScreen: x/w = 2048 + 256 cx/cw, y/w = 2048 + 240 cy/cw, and its w is the view
// depth times ClipScreen[15] (0.0028 in a race), so the near plane is the view's NearZ in those units.

using Mat = std::array<float, 16>;  // rows v0..v3, row-vector convention (eMulVector)

constexpr std::int32_t kViewPlayer1 = 1;  // EVIEW_PLAYER1; 3 = rear-view mirror, 4-9 = car env-map cube faces

struct Draw {
    std::int32_t view_id;
    std::uint32_t model, solid, light, flags;
    float near_z, far_z, w_scale;  // eView NearZ / FarZ; ClipScreenMatrix[15], the screen w per unit of view depth
    Mat local, world_screen;
};

const char *g_dir = std::getenv("NFS_NATIVE_DUMP");
const std::uint64_t g_every = [] {
    const char *e = std::getenv("NFS_NATIVE_EVERY");
    return e ? std::max<std::uint64_t>(1, std::strtoull(e, nullptr, 10)) : 300;
}();
std::uint64_t g_next = 0;
bool g_recording = false;
std::vector<Draw> g_draws;
std::unordered_map<std::uint32_t, SolidMesh> g_meshes;          // by eSolid address
std::unordered_map<std::uint64_t, DecodedTexture> g_textures;   // by TextureInfo address and name hash

Mat read_mat(std::uint32_t a) {
    Mat m{};
    for (int i = 0; i < 16; ++i) m[i] = guest::rd<float>(a + static_cast<std::uint32_t>(i * 4));
    return m;
}

Mat mul(const Mat &a, const Mat &b) {  // a then b, row vectors: p * a * b
    Mat r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] + a[i * 4 + 2] * b[2 * 4 + j] + a[i * 4 + 3] * b[3 * 4 + j];
    return r;
}

const SolidMesh &mesh(std::uint32_t solid) {
    auto it = g_meshes.find(solid);
    if (it == g_meshes.end() || it->second.name_hash != guest::eSolid{solid}.NameHash())
        it = g_meshes.insert_or_assign(solid, decode_solid(guest::eSolid{solid})).first;
    return it->second;
}

const DecodedTexture *texture(std::uint32_t info, std::uint32_t hash) {
    if (!info) return nullptr;
    const std::uint64_t key = (static_cast<std::uint64_t>(info) << 32) | hash;
    auto it = g_textures.find(key);
    if (it == g_textures.end()) {
        DecodedTexture t;
        decode_texture(guest::TextureInfo{info}, t);
        it = g_textures.emplace(key, std::move(t)).first;
    }
    return it->second.rgba.empty() ? nullptr : &it->second;
}

struct Clip {
    float x, y, w, s, t, r, g, b, z = 0;
};

void render(const std::string &path) {
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(kWidth) * kHeight * 3, 0);
    std::vector<float> depth(static_cast<std::size_t>(kWidth) * kHeight, 1e30f);
    float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f;
    std::size_t tris = 0;
    // GS screen space: the eView WorldScreenMatrix maps to GS primitive coordinates (window offset included).
    // The window is found from the projected points themselves: x centred on 2048, 640x448 frame.
    const float ox = 2048.0f - kWidth / 2.0f, oy = 2048.0f - kHeight / 2.0f;
    if (const char *probe = std::getenv("NFS_NATIVE_PROBE")) {  // predicted GS vertices of one solid, for checking
        for (const Draw &d : g_draws) {
            if (d.view_id != kViewPlayer1) continue;
            std::string n;
            for (int i = 0; i < 24; ++i) {
                const char ch = static_cast<char>(guest::eSolid{d.solid}.Name(i));
                if (!ch) break;
                n += ch;
            }
            if (n.find(probe) == std::string::npos) continue;
            const Mat ls = mul(d.local, d.world_screen);
            const SolidMesh &m = mesh(d.solid);
            int shown = 0;
            for (const StripMesh &sm : m.strips)
                for (const Vertex &v : sm.vertices) {
                    if (shown >= 6) break;
                    const float X = v.x * ls[0] + v.y * ls[4] + v.z * ls[8] + ls[12], Y = v.x * ls[1] + v.y * ls[5] + v.z * ls[9] + ls[13];
                    const float Z = v.x * ls[2] + v.y * ls[6] + v.z * ls[10] + ls[14], W = v.x * ls[3] + v.y * ls[7] + v.z * ls[11] + ls[15];
                    if (W <= 0 || X / W < 1792.0f || X / W >= 2304.0f || Y / W < 1824.0f || Y / W >= 2272.0f) continue;  // on screen only
                    ++shown;
                    const float zw = Z / W;
                    std::uint32_t bits;
                    std::memcpy(&bits, &zw, 4);
                    std::fprintf(stderr, "[probe] %s x %.3f y %.3f z/w %.6f bits %u (24-bit %u)\n", n.c_str(), X / W - 1792.0f,
                                 Y / W - 1824.0f, zw, bits, bits & 0xFFFFFFu);
                }
        }
    }
    if (std::getenv("NFS_NATIVE_ZRANGE")) {  // z/w spread of the player view's vertices (GS Z window is z/w in [2, 4))
        long n = 0, behind = 0, below2 = 0, over3 = 0, over4 = 0;
        float lo = 1e30f, hi = -1e30f;
        for (const Draw &d : g_draws) {
            if (d.view_id != kViewPlayer1) continue;
            const Mat ls = mul(d.local, d.world_screen);
            for (const StripMesh &sm : mesh(d.solid).strips)
                for (const Vertex &v : sm.vertices) {
                    const float Z = v.x * ls[2] + v.y * ls[6] + v.z * ls[10] + ls[14], W = v.x * ls[3] + v.y * ls[7] + v.z * ls[11] + ls[15];
                    ++n;
                    if (W <= 0) { ++behind; continue; }
                    const float zw = Z / W;
                    lo = std::min(lo, zw), hi = std::max(hi, zw);
                    below2 += zw < 2, over3 += zw > 3, over4 += zw >= 4;
                }
        }
        std::fprintf(stderr, "[zrange] %s: %ld verts, behind %ld, z/w %.4f..%.4f, <2 %ld, >3 %ld, >=4 %ld\n", path.c_str(), n, behind,
                     lo, hi, below2, over3, over4);
    }
    int per_view[10] = {};
    {
        std::string names;
        int shown = 0;
        for (const Draw &d : g_draws) {
            if (d.view_id != kViewPlayer1 || shown >= 12) continue;
            std::string n;
            for (int i = 0; i < 24; ++i) {
                const char ch = static_cast<char>(guest::eSolid{d.solid}.Name(i));
                if (!ch) break;
                n += ch;
            }
            names += n + " ";
            ++shown;
        }
        for (int v = 0; v < 10; ++v) {
            const Draw *f = nullptr;
            int n = 0;
            for (const Draw &d : g_draws) if (d.view_id == v) { if (!f) f = &d; ++n; }
            const std::uint32_t vaddr = game::eViews + static_cast<std::uint32_t>(v) * 0x80, cam = guest::rd<std::uint32_t>(vaddr + 0x38);
            if (f && v <= 3)
                std::fprintf(stderr, "[native] view slot %d: %d draws, WS row3 (%.2f %.2f %.2f %.2f) camera 0x%08X pos (%.1f %.1f %.1f) WSptr 0x%08X\n",
                             v, n, f->world_screen[12], f->world_screen[13], f->world_screen[14], f->world_screen[15], cam,
                             cam ? guest::rd<float>(cam + 0x40) : 0.f, cam ? guest::rd<float>(cam + 0x44) : 0.f,
                             cam ? guest::rd<float>(cam + 0x48) : 0.f, guest::rd<std::uint32_t>(vaddr + 0x4C));
        }
        const Draw *first = nullptr;
        for (const Draw &d : g_draws) if (d.view_id == kViewPlayer1) { first = &d; break; }
        if (first)
            std::fprintf(stderr, "[native] player1 WS row3 (%.2f %.2f %.2f %.2f) local row3 (%.1f %.1f %.1f) draws: %s\n",
                         first->world_screen[12], first->world_screen[13], first->world_screen[14], first->world_screen[15],
                         first->local[12], first->local[13], first->local[14], names.c_str());
    }
    int pick_x = -1, pick_y = -1;  // NFS_NATIVE_PICK=x,y: list the solids drawn at that pixel (debugging)
    if (const char *pick = std::getenv("NFS_NATIVE_PICK")) std::sscanf(pick, "%d,%d", &pick_x, &pick_y);
    for (const Draw &d : g_draws) {
        if (d.view_id >= 0 && d.view_id < 10) ++per_view[d.view_id];
        if (d.view_id != kViewPlayer1) continue;
        if (const char *only = std::getenv("NFS_NATIVE_ONLY")) {  // debugging: draw solids whose name contains this
            std::string n;
            for (int i = 0; i < 24; ++i) {
                const char ch = static_cast<char>(guest::eSolid{d.solid}.Name(i));
                if (!ch) break;
                n += ch;
            }
            if (n.find(only) == std::string::npos) continue;
        }
        const SolidMesh &m = mesh(d.solid);
        const Mat ls = mul(d.local, d.world_screen);
        const float near_w = d.near_z * d.w_scale;
        for (const StripMesh &sm : m.strips) {
            const DecodedTexture *tex = texture(sm.texture_info, sm.texture_hash);
            std::vector<Clip> cv(sm.vertices.size());
            for (std::size_t i = 0; i < sm.vertices.size(); ++i) {
                const Vertex &v = sm.vertices[i];
                const float X = v.x * ls[0] + v.y * ls[4] + v.z * ls[8] + ls[12];
                const float Y = v.x * ls[1] + v.y * ls[5] + v.z * ls[9] + ls[13];
                const float W = v.x * ls[3] + v.y * ls[7] + v.z * ls[11] + ls[15];
                const float Z = v.x * ls[2] + v.y * ls[6] + v.z * ls[10] + ls[14];
                cv[i] = Clip{X, Y, W, v.s, v.t, v.r / 128.0f, v.g / 128.0f, v.b / 128.0f, Z};
            }
            for (std::size_t k = 0; k + 2 < sm.indices.size(); k += 3) {
                // clip the triangle against w = kNearW (Sutherland-Hodgman on one plane), then fan it
                Clip poly[4];
                int n = 0;
                for (int e = 0; e < 3; ++e) {
                    const Clip &a = cv[sm.indices[k + e]], &b = cv[sm.indices[k + (e + 1) % 3]];
                    const bool ain = a.w >= near_w, bin = b.w >= near_w;
                    if (ain) poly[n++] = a;
                    if (ain != bin) {
                        const float t = (near_w - a.w) / (b.w - a.w);
                        const auto lerp = [t](float x, float y) { return x + (y - x) * t; };
                        poly[n++] = Clip{lerp(a.x, b.x), lerp(a.y, b.y), near_w, lerp(a.s, b.s), lerp(a.t, b.t),
                                         lerp(a.r, b.r), lerp(a.g, b.g), lerp(a.b, b.b), lerp(a.z, b.z)};
                    }
                }
                for (int f = 1; f + 1 < n; ++f) {
                const Clip *c[3] = {&poly[0], &poly[f], &poly[f + 1]};
                float sx[3], sy[3], iw[3];
                for (int j = 0; j < 3; ++j) {
                    iw[j] = 1.0f / c[j]->w;
                    sx[j] = c[j]->x * iw[j] - ox;
                    sy[j] = c[j]->y * iw[j] - oy;
                    minx = std::min(minx, sx[j]), maxx = std::max(maxx, sx[j]);
                    miny = std::min(miny, sy[j]), maxy = std::max(maxy, sy[j]);
                }
                const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sy[1] - sy[0]) * (sx[2] - sx[0]);
                if (std::fabs(area) < 1e-6f) continue;
                const int x0 = std::max(0, static_cast<int>(std::floor(std::min({sx[0], sx[1], sx[2]}))));
                const int x1 = std::min(kWidth - 1, static_cast<int>(std::ceil(std::max({sx[0], sx[1], sx[2]}))));
                const int y0 = std::max(0, static_cast<int>(std::floor(std::min({sy[0], sy[1], sy[2]}))));
                const int y1 = std::min(kHeight - 1, static_cast<int>(std::ceil(std::max({sy[0], sy[1], sy[2]}))));
                if (x0 > x1 || y0 > y1) continue;
                ++tris;
                for (int py = y0; py <= y1; ++py)
                    for (int px = x0; px <= x1; ++px) {
                        const float fx = px + 0.5f, fy = py + 0.5f;
                        float b0 = ((sx[1] - fx) * (sy[2] - fy) - (sy[1] - fy) * (sx[2] - fx)) / area;
                        float b1 = ((sx[2] - fx) * (sy[0] - fy) - (sy[2] - fy) * (sx[0] - fx)) / area;
                        const float b2 = 1.0f - b0 - b1;
                        if (b0 < 0 || b1 < 0 || b2 < 0) continue;
                        const float inv = b0 * iw[0] + b1 * iw[1] + b2 * iw[2];
                        const float wz = 1.0f / inv;  // view depth, smaller is nearer
                        const std::size_t at = static_cast<std::size_t>(py) * kWidth + px;
                        if (pick_x == px && pick_y == py) {
                            std::string n;
                            for (int i = 0; i < 24; ++i) {
                                const char ch = static_cast<char>(guest::eSolid{d.solid}.Name(i));
                                if (!ch) break;
                                n += ch;
                            }
                            const guest::TextureInfo ti{sm.texture_info};
                            std::fprintf(stderr, "[pick] %d,%d %s depth %.2f %s  tex 0x%08X order %d sort %d fx %d semi %d writez %d alphabits %d fix %d\n", px, py,
                                         n.c_str(), wz, wz >= depth[at] ? "hidden" : "drawn", ti.NameHash(), ti ? ti.RenderingOrder() : -1,
                                         ti ? ti.ApplyAlphaSorting() : -1, ti ? ti.TextureFx() : -1, ti ? ti.IsAnySemitransparencyFlag() : -1,
                                         ti ? ti.bWriteZ() : -1, ti ? ti.AlphaBits() : -1, ti ? ti.AlphaFix() : -1);
                            std::fprintf(stderr, "[pick]   tri z/w %.4f %.4f %.4f  w %.4f %.4f %.4f  near_w %.4f\n", c[0]->z / c[0]->w,
                                         c[1]->z / c[1]->w, c[2]->z / c[2]->w, c[0]->w, c[1]->w, c[2]->w, near_w);
                        }
                        if (wz >= depth[at]) continue;
                        const float p0 = b0 * iw[0] * wz, p1 = b1 * iw[1] * wz, p2 = b2 * iw[2] * wz;
                        float r = p0 * c[0]->r + p1 * c[1]->r + p2 * c[2]->r;
                        float g = p0 * c[0]->g + p1 * c[1]->g + p2 * c[2]->g;
                        float b = p0 * c[0]->b + p1 * c[1]->b + p2 * c[2]->b;
                        if (tex) {
                            const float s = p0 * c[0]->s + p1 * c[1]->s + p2 * c[2]->s;
                            const float t = p0 * c[0]->t + p1 * c[1]->t + p2 * c[2]->t;
                            int tx = static_cast<int>(std::floor(s * tex->width)) % tex->width;
                            int ty = static_cast<int>(std::floor(t * tex->height)) % tex->height;
                            if (tx < 0) tx += tex->width;
                            if (ty < 0) ty += tex->height;
                            const std::uint8_t *texel = &tex->rgba[(static_cast<std::size_t>(ty) * tex->width + tx) * 4];
                            if (texel[3] < 64) continue;  // alpha test
                            r *= texel[0], g *= texel[1], b *= texel[2];
                        } else {
                            r *= 255, g *= 255, b *= 255;
                        }
                        depth[at] = wz;
                        rgb[at * 3 + 0] = static_cast<std::uint8_t>(std::clamp(r, 0.0f, 255.0f));
                        rgb[at * 3 + 1] = static_cast<std::uint8_t>(std::clamp(g, 0.0f, 255.0f));
                        rgb[at * 3 + 2] = static_cast<std::uint8_t>(std::clamp(b, 0.0f, 255.0f));
                    }
                }
            }
        }
    }
    const auto write_ppm = [](const std::string &file, const std::vector<std::uint8_t> &pixels) {
        if (std::FILE *f = std::fopen(file.c_str(), "wb")) {
            std::fprintf(f, "P6\n%d %d\n255\n", kWidth, kHeight);
            std::fwrite(pixels.data(), 1, pixels.size(), f);
            std::fclose(f);
        }
    };
    write_ppm(path, rgb);
    if (std::getenv("NFS_NATIVE_GPU") && gpu_available()) {
        std::vector<GpuDraw> gd;
        for (const Draw &d : g_draws)
            if (d.view_id == kViewPlayer1) {
                GpuDraw g;
                g.solid = d.solid;
                const Mat ls = mul(d.local, d.world_screen);
                std::copy(ls.begin(), ls.end(), g.local_screen.begin());
                g.near_w = d.near_z * d.w_scale;
                g.far_w = d.far_z * d.w_scale;
                gd.push_back(g);
            }
        if (!gd.empty()) {
            float lo = 1e30f, hi = -1e30f;
            for (const GpuDraw &g : gd) lo = std::min(lo, g.far_w), hi = std::max(hi, g.far_w);
            std::fprintf(stderr, "[native] GPU far_w %.4g..%.4g near_w %.4g (FarZ %.6g w_scale %.6g)\n", lo, hi, gd[0].near_w,
                         g_draws.empty() ? 0.f : g_draws[0].far_z, g_draws.empty() ? 0.f : g_draws[0].w_scale);
        }
        std::vector<std::uint8_t> gpu_rgb;
        GpuTarget target;
        target.width = kWidth, target.height = kHeight;
        target.origin_x = 2048.0f - kWidth / 2.0f, target.origin_y = 2048.0f - kHeight / 2.0f;
        if (gpu_render(gd, target, gpu_rgb)) {
            std::string gpu_path = path;
            gpu_path.replace(gpu_path.rfind("native_"), 7, "gpu_");
            write_ppm(gpu_path, gpu_rgb);
        }
    }
    std::fprintf(stderr, "[native] frame %s: %zu draws (player1 %d, mirror %d, envmap %d), %zu triangles drawn\n", path.c_str(),
                 g_draws.size(), per_view[1], per_view[3], per_view[4] + per_view[5] + per_view[6] + per_view[7] + per_view[8] + per_view[9], tris);
    (void)minx, (void)maxx, (void)miny, (void)maxy;
}

}

bool frame_capture_enabled() { return g_dir != nullptr; }

void record_model(std::uint32_t model, std::uint32_t local_to_world, std::uint32_t light_context, std::uint32_t flags) {
    if (!g_recording || !model || !local_to_world) return;
    const guest::eModel m{model};
    const guest::eSolid solid = m.Solid();
    const std::uint32_t view = guest::rd<std::uint32_t>(kCurrentStuffView);
    if (!solid || !view) return;
    const std::uint32_t ws = guest::eView{view}.WorldScreenMatrix().a;
    if (!ws) return;
    constexpr std::uint32_t kViews = game::eViews;  // eView eViews[10] (debuginfo/globals.h)
    const std::int32_t slot = view >= kViews && view < kViews + 10 * 0x80 ? static_cast<std::int32_t>((view - kViews) / 0x80) : -1;
    const std::uint32_t cs = guest::eView{view}.ClipScreenMatrix().a;
    const float w_scale = cs ? guest::rd<float>(cs + 15 * 4) : 1.0f;
    g_draws.push_back(Draw{slot, model, solid.a, light_context, flags, guest::eView{view}.NearZ(), guest::eView{view}.FarZ(), w_scale,
                           read_mat(local_to_world), read_mat(ws)});
}

void dump_view_matrices() {
    const std::uint32_t v = game::eViews + 0x80;  // eViews[1]
    const char *names[] = {"WorldView", "WorldClip", "WorldScreen", "WorldScreenClip", "ClipScreen", "ViewScreen"};
    const std::uint32_t offs[] = {0x44, 0x48, 0x4C, 0x50, 0x54, 0x58};
    for (int k = 0; k < 6; ++k) {
        const std::uint32_t m = guest::rd<std::uint32_t>(v + offs[k]);
        std::fprintf(stderr, "[matrix] %s", names[k]);
        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %.6g", m ? guest::rd<float>(m + i * 4) : 0.f);
        std::fprintf(stderr, "\n");
    }
    const std::uint32_t cam = guest::rd<std::uint32_t>(v + 0x38);
    std::fprintf(stderr, "[matrix] camera pos %.4g %.4g %.4g H %.6g near %.6g far %.6g fov %.6g\n", guest::rd<float>(cam + 0x40),
                 guest::rd<float>(cam + 0x44), guest::rd<float>(cam + 0x48), guest::rd<float>(v + 8), guest::rd<float>(v + 0xC),
                 guest::rd<float>(v + 0x10), guest::rd<float>(v + 0x18));
}

void end_frame() {
    if (!g_dir) return;
    if (std::getenv("NFS_NATIVE_DUMP_MATRICES") && ps2::frame_count() >= 3000 && ps2::frame_count() < 3003) dump_view_matrices();
    const std::uint64_t now = ps2::frame_count();
    static std::uint64_t calls = 0;
    if (std::getenv("NFS_NATIVE_TRACE_CAMERA") && ++calls % 30 == 0) {
        const std::uint32_t view = guest::rd<std::uint32_t>(kCurrentStuffView);
        const std::uint32_t cam = guest::rd<std::uint32_t>(game::eViews + 0x80 + 0x38);
        std::fprintf(stderr, "[native] frame %llu call %llu current view 0x%08X slot1 camera pos (%.1f %.1f %.1f) active %d\n",
                     static_cast<unsigned long long>(now), static_cast<unsigned long long>(calls), view,
                     cam ? guest::rd<float>(cam + 0x40) : 0.f, cam ? guest::rd<float>(cam + 0x44) : 0.f,
                     cam ? guest::rd<float>(cam + 0x48) : 0.f, guest::rd<std::int8_t>(game::eViews + 0x80 + 4));
    }
    if (g_recording) {
        render(std::string(g_dir) + "/native_" + std::to_string(now) + ".ppm");
        g_recording = false;
        g_draws.clear();
    }
    if (now + 2 >= g_next) {  // record the game frame that will be on screen at the next multiple
        g_recording = true;
        g_next = (now / g_every + 1) * g_every;
    }
}

}
