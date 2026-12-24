// Gran Turismo 3's body for car 67 "Porsche 911 GT3" (the lead, 2026-11-10; GT_CAR_PIPELINE.md step 4). Modern mode, in
// races the player's car only, and (H79 0b) the car select's 3D car when it shows car 67: its model is the 911 Turbo's (new_cars.cpp), and where the native renderer draws that
// model's body (the solids 911TURBO_A .. _D, its LODs) at the player's car, the GT3 body is drawn instead, with the 911
// Turbo body's lighting, reflection pass and draw groups; the 911's own parts the GT3 body has (side mirrors, licence
// plates, wipers, the scuff overlay) are not drawn. Wheels, brakes, lights, shadow, the cabin and the driver stay the game's.
//
// The body: scripts/gt3_model_convert.py makes NFS_GT3_BODY (default <data folder>/exports/
// po0001/po0001_body.gt3m) from gt3tool's glTF export (game data: never in git). GT3: +Y up, the nose towards -Z,
// metres. Fitted once to the 911 Turbo's own body (911TURBO_A decoded): its up axis z, its length the longer of x / y,
// the nose's side found from where each body's roof is (the 996's cabin sits behind the middle on both), the left from
// up x forward; centred on the 911 body's length and width, the bottoms level. NFS_GT3_BODY_SCALE (default 1.034, the wheelbases' ratio): its size.
// The GT3 primitives become strips appended to the job's (ModelJob::strips), each with its own texture: opaque and
// cut-out ones in the 911 body's main opaque draw group with its biggest strip's VU1 flags / material (lighting, the env
// pass), blended ones (glass) in a blended group when the job has one. The 911's own strips get no texture (not drawn).
// NFS_GT3_BODY=0: off (the 911 Turbo's body).

#include "exact_parse.hpp"
#include "paths.hpp"
#include "render_list.hpp"
#include "exact_math.hpp"
#include "car_snow.hpp"
#include "cop_skins.hpp"
#include "port/coupling_probe.hpp"
#include "gt3_body.hpp"
#include "lan_lobby_cars.hpp"
#include "lan_stream.hpp"
#include "compose.hpp"
#include "players.hpp"

#include "game/game.hpp"
#include "ghost.hpp"
#include "customize.hpp"
#include "guest_types.hpp"
#include "modern_mode.hpp"
#include "new_cars.hpp"
#include "solid_geometry.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <unordered_map>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <zlib.h>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

namespace native::gt3_body {

namespace {

float tail_dim_share() {
    static const float share = [] { const char *e = std::getenv("NFS_TAIL_DIM"); return e ? std::clamp(std::strtof(e, nullptr), 0.0f, 1.0f) : 0.4f; }();
    return share;
}

constexpr std::int32_t kGt3 = 67;  // the Porsche 911 GT3 (its paints: paint_colour)

struct Prim {
    int texture = -1, mode = 0;  // mode 0 opaque, 1 cut out, 2 blended, 3 additive (H101: GT3's specular overlays: left out)
    int role = 0;                // (H101) 0 mat, 1 paint, 2 glass, 3 lamp, 4 brake (gt3_model_convert.py; for the lights work)
    std::vector<float> v;        // 12 floats a vertex: x y z, nx ny nz, u v, r g b a (0..1)
    std::vector<std::uint16_t> idx;
    // (M-101 C2, version 3: gt4_to_gtcar.py) the GT model's own pass list: the pass (0 base, 1 colour only, 2 alpha only, 3
    // reflection layer; -1: an older file), the callback branch (bit 0 day, 1 night, 2 tail lamps off, 3 on; 0 always), the
    // GS state (bit 0 alpha test, 1 no depth writes, 2 destination alpha test, 3 no alpha test), the material rows
    int gt_pass = -1, gt_branch = 0, gt_state = 0;
    std::array<float, 16> gt_rows{};
    // (H160) the authored damage, one a vertex (none: the car has no <code>_DAMAGE.bin): the BodyDamageKey, the scuff weight
    std::vector<std::uint32_t> dents;
    std::vector<std::uint8_t> scuff;
    TextureRef dim;  // (dim_tails) a tail lamp's unlit part with the lights on: its texture with a share of the lit part's; none: the car has GT4's own
};
struct Body {
    bool damage = false;                 // (H160) its prims have dents; their x / z and y by these (a GT4 body swap is turned and scaled)
    float dent_xz = 1.0f, dent_y = 1.0f;
    std::vector<TextureRef> textures;
    std::vector<Prim> prims;
    // (version 2, H79) per paint, the textures that differ from paint 0's: the full texture list for each paint
    std::vector<std::vector<TextureRef>> paints;
    // (a GT4 rim) drawn without NFS's env (reflection) pass: a painted rim (rim_body's kMatteRims)
    bool matte = false;
    bool gtcar = false;  // (M-101) a version 3 file: the GT model's pass list
    // (2026-11-18, the light sources) GT4's own lamp table (scripts/gt4_lamps.py: exports/<id>/lamps.txt): 1 head, 2 tail, 3
    // brake, each its flare point in the body file's frame (place_flares fits it as the body's vertices)
    std::vector<std::pair<int, std::array<float, 3>>> lamps;
    std::vector<std::array<float, 6>> exhausts;  // GT4's exhaust ends (scripts/gt4_exhausts.py: exports/<id>/exhaust.txt): position, direction, in the lamps' frame
    // (2026-12-13) the file's head lamps are the eyes of the lights-on texture (scripts/gt4_lamp_eyes.py: an "eyes" line) and
    // only the MAIN ones are "head" (the tool's choice, from GT4's table; the fog / bumper lamps "headlow": kind 4, no glint)
    bool lamp_eyes = false;
    // (the lead 2026-11-19: "remove the old numberplates", "place the new plates where the old plates sit") the GT body's own
    // plates (scripts/gt4_plate_parts.py: exports/<id>/plates.txt; the Clio's, the RX-7's, the Vantage's, the 911 GT3's): each its centre, outward
    // facing and half width / height in the body file's frame; their parts are left out of prims (NFS_GT_PLATES=0: kept)
    std::vector<std::array<float, 8>> gt_plates;
    // (step 2, 2026-11-19: GT4's colours) a pass-list file's paints, compressed (gt4_to_gtcar.py "PNT1": per paint, the
    // textures that colour changes): unpacked by the loader thread when a car first wears one (lazy: the GT4 cars have up to
    // 15 colours of 15-70 MB each); paint 0 is the textures themselves
    struct PaintTex {
        std::uint32_t index;
        std::uint16_t w, h;
        std::vector<std::uint8_t> blob;
    };
    std::vector<std::shared_ptr<const std::vector<PaintTex>>> paint_blobs;
    std::map<int, std::vector<TextureRef>> lazy;  // the paints unpacked so far (their full texture lists)
    std::map<int, std::uint64_t> lazy_used;       // (H160) the tick each was last worn: one in use is never dropped
    std::map<std::uint32_t, int> shown;           // (H160) per car drawn (its CarRenderInfo / front end node) the paint it wore last: shown while its next one unpacks
    // (H95) per paint its swatch colour from its own texels (0xBBGGRR, -1 none; paint_medians): worked out on the loader
    // thread with the body (30-45 ms of texels a car on the game thread before)
    std::vector<std::int64_t> paint_rgb;
};

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_GT3_BODY"); return !(e && *e == '0'); }();
    return v && native::modern_mode::on();
}

std::string exports_dir() {
    return native::paths::exports();
}
bool native_on();
std::string body_path(const char *id, bool env) {
    if (const char *e = env ? std::getenv("NFS_GT3_BODY_FILE") : nullptr) return e;
    const std::string dir = exports_dir() + id + "/";
    // (M-101 C2) with NFS_GT_NATIVE=1 the GT model's own pass list (gt4_to_gtcar.py) when the car has one
    if (native_on() && std::ifstream(dir + id + "_body3.gt3m")) return dir + id + "_body3.gt3m";
    // (H79) the body with its paints (gt3_model_convert.py --paints) when it is there, else paint 0's only
    if (std::ifstream(dir + id + "_body_paints.gt3m")) return dir + id + "_body_paints.gt3m";
    return dir + id + "_body.gt3m";
}

// (H79 step 0c) the GT3's wheels, one right-hand wheel per axle (its rim and tyre): gt3_model_convert.py ... wheel_fr,wheel_fr_tyre
std::string wheel_path(const char *id, bool front) { return exports_dir() + id + "/" + id + "_wheel_" + (front ? "front" : "rear") + ".gt3m"; }

std::shared_ptr<PreparedTexture> texture_from(const std::vector<std::uint8_t> &d, std::size_t at, std::uint16_t w, std::uint16_t h) {
    const std::size_t bytes = static_cast<std::size_t>(w) * h * 4;
    auto t = std::make_shared<PreparedTexture>();
    t->gt = true;
    t->image.width = w, t->image.height = h;
    t->image.rgba.assign(d.begin() + static_cast<std::ptrdiff_t>(at), d.begin() + static_cast<std::ptrdiff_t>(at + bytes));
    // the converter wrote the PS2's 0..0x80 alpha; the renderer's images have 0..255 (0x80 = 255)
    for (std::size_t k = 3; k < t->image.rgba.size(); k += 4) t->image.rgba[k] = static_cast<std::uint8_t>(std::min(255, t->image.rgba[k] * 255 / 128));
    t->alpha = 0x44, t->fix = 0, t->alpha_test = false, t->ok = true;
    return t;
}

template <typename T> T rd(const std::vector<std::uint8_t> &d, std::size_t &at) {
    T v{};
    if (at + sizeof(T) <= d.size()) std::memcpy(&v, &d[at], sizeof(T));
    at += sizeof(T);
    return v;
}

bool load(Body &b, const std::string &path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    // (H90: the lead's 1 s freeze picking a roster car) one read, not a byte at a time
    std::vector<std::uint8_t> d(static_cast<std::size_t>(f.tellg()));
    f.seekg(0);
    f.read(reinterpret_cast<char *>(d.data()), static_cast<std::streamsize>(d.size()));
    if (d.size() < 16 || std::memcmp(d.data(), "GT3M", 4) != 0) return false;
    std::size_t at = 4;
    const std::uint32_t version = rd<std::uint32_t>(d, at);
    if (version != 1 && version != 2 && version != 3) return false;
    b.gtcar = version == 3;
    const std::uint32_t ntex = rd<std::uint32_t>(d, at), nprim = rd<std::uint32_t>(d, at);
    std::vector<std::shared_ptr<PreparedTexture>> texs;
    std::vector<std::array<std::size_t, 3>> tex_at;  // (NFS_GT_WHITE) each texture's bytes, width, height
    for (std::uint32_t i = 0; i < ntex; ++i) {
        // (H90) bit 15 of the width / height: clamped in s / t (GT3's CLAMP_TO_EDGE; the R34's windscreen frame, its UVs out
        // to 2.7, tiled across the bonnet as dark bands when repeated); older files have no bits: repeated, as before
        const std::uint16_t ws = rd<std::uint16_t>(d, at), hs = rd<std::uint16_t>(d, at);
        const std::uint16_t w = ws & 0x7FFFu, h = hs & 0x7FFFu;
        const std::size_t bytes = static_cast<std::size_t>(w) * h * 4;
        if (at + bytes > d.size()) return false;
        tex_at.push_back({at, w, h});
        texs.push_back(texture_from(d, at, w, h));
        texs.back()->clamp_s = (ws & 0x8000u) != 0, texs.back()->clamp_t = (hs & 0x8000u) != 0;
        at += bytes;
    }
    for (std::uint32_t i = 0; i < nprim; ++i) {
        Prim p;
        p.texture = rd<std::int32_t>(d, at), p.mode = rd<std::uint8_t>(d, at), p.role = rd<std::uint8_t>(d, at);
        const std::uint16_t state = rd<std::uint16_t>(d, at);
        const std::uint32_t nv = rd<std::uint32_t>(d, at), ni = rd<std::uint32_t>(d, at);
        if (version == 3) {  // (M-101: pass, branch, state, the material rows; no mode / role)
            p.gt_pass = p.mode, p.gt_branch = p.role, p.gt_state = state;
            p.mode = (state & 1u) ? 1 : 0, p.role = 0;
            if (at + 64 > d.size()) return false;
            for (float &r : p.gt_rows) r = rd<float>(d, at);
        }
        if (at + static_cast<std::size_t>(nv) * 36 + static_cast<std::size_t>(ni) * 2 > d.size()) return false;
        p.v.resize(static_cast<std::size_t>(nv) * 12);
        for (std::uint32_t k = 0; k < nv; ++k) {
            for (int c = 0; c < 8; ++c) p.v[k * 12 + c] = rd<float>(d, at);
            for (int c = 0; c < 4; ++c) p.v[k * 12 + 8 + c] = rd<std::uint8_t>(d, at) / 255.0f;
        }
        p.idx.resize(ni);
        for (std::uint32_t k = 0; k < ni; ++k) p.idx[k] = rd<std::uint16_t>(d, at);
        if (p.mode == 1 && p.texture >= 0 && p.texture < static_cast<int>(texs.size())) texs[p.texture]->alpha_test = true;  // cut out: coverage
        // (H101, the lead: "solid silver" headlamps on the S4 / Nismo GT-R LM / 400R) GT3's specular overlays, added over the
        // lamp / grille in GT3 and lit by its specular term only (black away from the highlight): drawn as a plain part they
        // were flat grey sheets over the lamps. Left out: the lamp's own body pass shows, as GT3 shows it off the highlight
        if (p.mode == 3 && version != 3) continue;
        b.prims.push_back(std::move(p));
    }
    // NFS_GT_WHITE=1 (a debug switch, the lead 2026-11-18: "white only for body gaps"): a GT4 body's gaps - its paint textures'
    // alpha-0 texels, which gt4_import fills black (GT4 shows what lies behind them) - drawn white, so a gap that hides against
    // a dark part shows
    if (static const bool white = std::getenv("NFS_GT_WHITE") != nullptr; white) {
        std::vector<bool> paint(texs.size(), false);
        for (const Prim &p : b.prims)
            if (p.role == 1 && p.texture >= 0 && static_cast<std::size_t>(p.texture) < paint.size()) paint[static_cast<std::size_t>(p.texture)] = true;
        for (std::size_t i = 0; i < texs.size(); ++i) {
            if (!paint[i]) continue;
            const auto [off, w, h] = tex_at[i];
            bool any = false;
            // NFS_GT_WHITE=paint (for checking which panels are paint): the whole paint grey-white instead, each texel's
            // brightness scaled so the texture's median is near white (GT4's shading kept)
            static const bool whole = std::string(std::getenv("NFS_GT_WHITE")) == "paint";
            float scale = 0;
            if (whole) {
                std::vector<int> lum;
                for (std::size_t k = 0; k < w * h; ++k)
                    if (d[off + 4 * k + 3]) lum.push_back((d[off + 4 * k] * 54 + d[off + 4 * k + 1] * 183 + d[off + 4 * k + 2] * 19) >> 8);
                if (!lum.empty()) {
                    std::nth_element(lum.begin(), lum.begin() + static_cast<std::ptrdiff_t>(lum.size() / 2), lum.end());
                    scale = 215.0f / static_cast<float>(std::max(lum[lum.size() / 2], 8));
                }
            }
            for (std::size_t k = 0; k < w * h; ++k) {
                std::uint8_t *q = &d[off + 4 * k];
                if (q[3] == 0) q[0] = q[1] = q[2] = 255, any = true;
                else if (scale > 0) {
                    const int l = (q[0] * 54 + q[1] * 183 + q[2] * 19) >> 8;
                    q[0] = q[1] = q[2] = static_cast<std::uint8_t>(std::min(255.0f, static_cast<float>(l) * scale)), any = true;
                }
            }
            if (!any) continue;
            auto t = texture_from(d, off, static_cast<std::uint16_t>(w), static_cast<std::uint16_t>(h));
            t->alpha_test = texs[i]->alpha_test, t->clamp_s = texs[i]->clamp_s, t->clamp_t = texs[i]->clamp_t;
            texs[i] = std::move(t);
        }
    }
    // (version 3) GT4's colours, compressed, after the parts: "PNT1", u32 paints, per paint u32 count, (u32 texture, u16 w, u16 h,
    // u32 size, zlib RGBA) - kept as they are (unpacked when worn)
    if (version == 3 && at + 8 <= d.size() && std::memcmp(d.data() + at, "PNT1", 4) == 0) {
        at += 4;
        const std::uint32_t npaints = rd<std::uint32_t>(d, at);
        for (std::uint32_t p = 0; p < npaints && p < 64; ++p) {
            auto list = std::make_shared<std::vector<Body::PaintTex>>();
            const std::uint32_t n = rd<std::uint32_t>(d, at);
            for (std::uint32_t k = 0; k < n; ++k) {
                if (at + 12 > d.size()) return false;
                Body::PaintTex t;
                t.index = rd<std::uint32_t>(d, at), t.w = rd<std::uint16_t>(d, at), t.h = rd<std::uint16_t>(d, at);
                const std::uint32_t size = rd<std::uint32_t>(d, at);
                if (at + size > d.size()) return false;
                t.blob.assign(d.begin() + static_cast<std::ptrdiff_t>(at), d.begin() + static_cast<std::ptrdiff_t>(at + size));
                at += size;
                list->push_back(std::move(t));
            }
            b.paint_blobs.push_back(std::move(list));
        }
    }
    // (version 2) the paints: each a copy of the texture list with its own textures put in (cut out ones keep alpha_test)
    if (version == 2) {
        const std::uint32_t npaints = rd<std::uint32_t>(d, at);
        for (std::uint32_t p = 0; p < npaints && p < 64; ++p) {
            std::vector<TextureRef> list(texs.begin(), texs.end());
            const std::uint32_t n = rd<std::uint32_t>(d, at);
            for (std::uint32_t k = 0; k < n; ++k) {
                const std::uint32_t index = rd<std::uint32_t>(d, at);
                const std::uint16_t w = rd<std::uint16_t>(d, at), h = rd<std::uint16_t>(d, at);
                const std::size_t bytes = static_cast<std::size_t>(w) * h * 4;
                if (at + bytes > d.size()) return false;
                if (index < list.size()) {
                    auto t = texture_from(d, at, w, h);
                    t->alpha_test = texs[index]->alpha_test;
                    t->clamp_s = texs[index]->clamp_s, t->clamp_t = texs[index]->clamp_t;
                    list[index] = std::move(t);
                }
                at += bytes;
            }
            b.paints.push_back(std::move(list));
        }
    }
    for (auto &t : texs) b.textures.push_back(std::move(t));
    return !b.prims.empty();
}

// the fit's mapping (GT3 -> the 911's model space): forward / up / left axes, offset, scale and the GT3 body's middles
struct Fit {
    float f[3], u[3], l[3], off[3], scale, mid_f, mid_l, bottom;
    void dir(const float *g, float *out, float s) const {  // a GT3 direction (x right, y up, z back), times s
        const float gf = -g[2], gu = g[1], gl = -g[0];
        for (int k = 0; k < 3; ++k) out[k] = s * (f[k] * gf + u[k] * gu + l[k] * gl);
    }
    void point(const float *g, float *out) const {
        const float gf = -g[2] - mid_f, gu = g[1] - bottom, gl = -g[0] - mid_l;
        for (int k = 0; k < 3; ++k) out[k] = off[k] + scale * (f[k] * gf + u[k] * gu + l[k] * gl);
    }
};
struct Wheel {
    Body body;
    MeshRef mesh;          // in the wheel's frame, centred on the tyre
    float centre[3] = {};  // the right-hand tyre's middle in the 911's model space (the fit)
    float radius = 0;      // the GT3 tyre's, GT3 metres
    float drop = 0;        // (0d) how far below NFS's wheel point it is drawn: its tyre, smaller than NFS's, still on the road
};

// (the lead, 2026-11-10: a second GT car, the Pagani Zonda C12S) the Gran Turismo cars drawn on an NFS model car (their
// new_cars.cpp entries): car 67 the Porsche 911 GT3 on the 911 Turbo (every number tuned by the lead: kept, its NFS_GT3_*
// variables still apply), car 68 the Pagani Zonda C12S (Gran Turismo 3's pg0002) on the Carrera GT, its fit measured: the
// size from the wheelbases (the NFS model car's WheelInfo axles / GT3's), the height the measured one, its own GT4 rim.
constexpr float kDefaultRimScale = 0.955f;  // (H90) the medium BBS size (customize.cpp's "@0.955")
struct Car {
    std::int32_t type;
    const char *base;         // the NFS model car's solids' prefix (its BaseModelName)
    const char *id;           // the GT3 car (exports/<id>/: <id>_body[_paints].gt3m, <id>_wheel_front / _rear.gt3m)
    const char *rim;          // its own GT4 rim ("": NFS_GT4_RIM_FILE / bbs_002w)
    float gt3_wheelbase;      // m (gt3tool car); 0: the scale below
    float scale, lower, front_shift, rear_shift, wheel_size;  // car 67's tuned numbers (scale / lower < 0: measured)
    bool env;                 // the NFS_GT3_* variables apply
    // the NFS model car's nose along its length axis: 0 found from the roofs (car 67), -1 / +1 that sign (car 68: the Carrera
    // GT is a roadster, its "roof" the roll hoops behind the seats: the roof test turned the Zonda round, the lead's R1
    // 2026-11-10 20:50: "front became back, left became right"; NFS's models have the nose at -x, the 911 Turbo's found so)
    int nose;
    // the NFS model car's type: its driver (CarTypeInfo DriverRenderingOffset +0xF0, the z at +0xF8) is put this car's body
    // lowering lower (car 68: the Carrera GT's driver sat 12.6 cm above the lowered Zonda, his head through its canopy, the
    // lead 2026-11-10); -1: the driver as the model car has it (the Porsche)
    std::int32_t driver_model;
    // (H84) the variable widening its drawn wheels (m per side): car 67 NFS_GT4_TRACK_OUT (as before), car 68
    // NFS_ZONDA_TRACK_OUT (new_cars.cpp widens its physics wheels by the same)
    const char *track_env;
    float track_default = 0;  // its drawn (and new_cars.cpp: physics) widening per side when track_env is not set, m
    float raise = 0;          // its body drawn this much higher than the measured lowering puts it, m (the lead's)
    // (H90, the lead 2026-11-15, for every imported car) its GT4 rim the 911 Turbo's rim size (whatever its model car's
    // tyre), and no driver drawn in a race (the helmet seen through the R34's rear window)
    // (the lead, later 2026-11-15: rim_911 cars' own rim at the medium BBS size, kDefaultRimScale)
    bool rim_911 = false, no_driver = false;
    // (H90, the roster batch: "tyres the size of a monster truck": NFS's 0.69 m tyre on GT3 cars whose own are 0.59 .. 0.65)
    // rim_911 cars: NFS's tyre drawn at its GT3 tyre's size, per axle (make_wheels: the GT3 tyre's radius x the body's scale
    // over NFS's tyre radius); 0 until fitted
    float axle_size[2] = {0, 0};
    // (H90, the lead 2026-11-15: "the webui thing") the live fit page's values (scripts/fit_server.py -> NFS_GT_FIT, default
    // tuning/gt_fit.txt, read again when it changes; poll_fit): body size x, body height (m, + up), tyre size x, track per
    // side (m, + out; physics and drawn: front, rear), wheel shift along the car (m, + forward; drawn: front, rear)
    float fit_pitch = 0;      // (H90) the fit page's rake, degrees (+ nose down), on top of the measured one
    float body_pitch = 0;     // (H90) radians, + nose down: the measured rake (front / rear clearances matched) + fit_pitch
    float pitch_x = 0;        // the point along the car it turns about (the axles' middle)
    float fit_scale = 1, fit_height = 0, fit_tyre = 1, fit_track[2] = {0, 0}, fit_shift[2] = {0, 0};
    float phys_y[4] = {0, 0, 0, 0}, phys_applied[4] = {0, 0, 0, 0};  // (poll_fit) the physics wheel y without / with fit_track
    // (H90, the lead 2026-11-15: "a 1 cm gap from the rim to the wheel well") >= 0: the body set so its arch lip (the
    // GT3 body's lowest outer point over each wheel, measured) sits this far above NFS's drawn tyre top, instead of the
    // measured 87 % lowering; raise still adds on top. < 0: as before
    float arch_gap = -1.0f;
    // its state
    Body body;
    bool tried = false, loaded = false;
    MeshRef mesh;
    Fit fit;
    Wheel wheels[2];  // front, rear
    int wheels_state = 0;  // 0 not tried, 1 loaded, -1 not there
    float nfs_out = 0;     // the NFS tyre's middle, outboard of its wheel point
    Mat car_matrix{};      // its body draw this frame (its frame places the wheels)
    float body_lower = 0;  // (0f) the body drawn this much lower (its up axis), once the wheels are made
    std::uint64_t car_frame = ~0ull;
    // (the lead 2026-11-18: AI racers in GT cars) per CarRenderInfo drawn this frame: its body draw's matrix and frame (the
    // wheels of several cars of one type each placed by their own body; car_matrix: the last one, as before)
    struct Placed {
        std::uint32_t ri;
        Mat matrix;
        std::uint64_t frame;
    };
    std::vector<Placed> placed;
    float tyre_radius = 0;  // the NFS tyre's radius (its box), for the drop
    float wheel_scale = 0, wheelbase = 1;  // (make_wheels)
    float shadow_k = 0;  // (fitted) its body's length over the NFS model car's body's: the shadow stretched by it
    int len_axis = 0;
    std::uint32_t body_a = 0;
    int told_lamps = -2;  // (M-100) the lamp state last logged
    std::int32_t told_lamps_table = -1;  // (the light sources) logged once a car
    int told_paint = -2;
    std::vector<std::pair<std::vector<int>, MeshRef>> shifted, wheel_shifted[2];
    int track_read = 0;
    float track_out = 0;  // (H84) track_env's value, read once
    // (step 4, HP2's plates: plate_part) its own plate texture (scripts/hp2_plates.py: exports/plates/<type>.plt; state 0 not
    // read, 1 read, -1 none), the fit page's plate values (front then rear: up, out, tilt in degrees, off) and where each
    // plate goes on the fitted body (centre, tilt), worked out for plate_mesh with plate_values
    int plate_state = 0;
    std::vector<std::uint8_t> plate_rgba;
    std::uint16_t plate_w = 0, plate_h = 0;
    std::array<float, 8> plate_fit{0, 0, 0, 0, 0, 0, 0, 0};
    struct PlateSpot {
        std::uint64_t waited = ~0ull;  // (the frame its search was first asked in and put off: plate_part)
        const void *mesh = nullptr;
        std::uint32_t solid = 0;
        std::array<float, 8> values{};
        bool ok = false;
        float centre[3] = {}, angle = 0;  // the plate's centre in the fitted body's frame, its turn about y (radians, the x-z plane)
        float from[3] = {}, from_angle = 0;  // the model car's plate's centre and facing
        float scale_w = 1, scale_h = 1;      // the model car's plate made the GT body's plate's size (across, up)
    } plate_spot[2];
    std::filesystem::file_time_type plates_when{};  // (the workbench's Plates tab) its plates.txt as last read: read again when it changes (poll_plates)
    // (H160, the lead 2026-12-17: the car viewer's Lights tab) exports/<id>/<id>_LIGHTS.txt, his: where each light's glint sits and which are on by themselves at each
    // time of day; read again within half a second of a save (poll_lights). Without one: as before (lamps.txt, the lit parts' middles; on at evening, night and dawn)
    struct Lights {
        bool has = false;
        std::vector<std::pair<int, std::array<float, 3>>> lamps;  // as Body::lamps: 1 head, 2 tail (on by itself), 3 brake (the pedal), 4 reverse, 5 fog, 6 semi headlight
        float semi = 0.75f;  // (the lead 2026-12-17: "per car intensity for the semi headlight") of a headlight's brightness
        bool on[4][6] = {{false, false, true, true, true, true}, {false, false, true, true, true, true}, {false, false, true, true, true, true}, {false, false, true, true, true, true}};  // [head, tail, fog, semi][TimeOfDay: day, overcast, evening, night, dawn; 5 the car select]
        std::filesystem::file_time_type when{};
    } lights;
};
Car g_cars[] = {
    {67, "911TURBO", "po0001", "", 0.0f, 2.429f / 2.350f, 0.095f, -0.030f, 0.04f, 0.93f, true, 0, -1, "NFS_GT4_TRACK_OUT"},
    {68, "CARRERAGT", "pg0002", "pgni0004w", 2.730f, -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, false, -1, 17, "NFS_ZONDA_TRACK_OUT", 0.03f},
    // (2026-11-11) car 70 the Volkswagen W12 Nardo: Gran Turismo 4's (vw__0008, the first GT4 car: obj_to_gt3m.py --yaml, stand-in
    // wheels at its arches, GT_CAR_PIPELINE.md section 14) on the Murcielago; its own GT4 rim
    // (nose +1: GT4's model faces the other way from GT3's in the fit's frame: with -1 the W12 came out turned round, the
    // lead's R1s 2026-11-11 00:21, its front wheels at x -1.35 where the Zonda's correct ones are at +1.22)
    // (the lead, 2026-11-11: "raise the car by 1.5 cm, increase the track width front and rear by 0.8 cm": 0.4 cm a side)
    {70, "MURCIELAGO", "vw__0008", "vw__0008w", 2.630f, -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, false, +1, 47, "NFS_W12_TRACK_OUT", 0.004f, 0.015f},
    // (2026-11-11) car 71 the BMW M3 GTR: GT4's road M3 GTR '03 (bmw_0012; the race car bmw_0003 first, the lead switched) on the
    // Carrera GT (its wheelbase only), its own GT4 rim; stand-in wheels at +-half its GT4 wheelbase (2.731); track / height for
    // the lead to tune (the race car's -2 cm / +1.5 cm were for its flared body)
    // (the lead's R1 2026-11-11 01:28: "raise the car by 2 cm, tuck the tyres in by 3 cm")
    // (H108, the lead 2026-11-17: imported again, scripts/gt4_import.py, on the roster's rules: the Mustang as model car, real
    // size, the arch gap, its rim at the BBS size, no driver; nose +1 as GT4's)
    {71, "MUSTANG", "bmw_0012", "bmw_0012w", 2.731f, -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, false, +1, 11, nullptr, 0.0f, 0.0f, true, true, 0.015f},
    // (H90) the rest of the lead's GT3 roster (scripts/gt3_import.py batch; a tree without the game-derived tables, or
    // PS2_NO_DISC_TABLES: none)
#if __has_include("roster/gt3_body_rows.inc") && !defined(PS2_NO_DISC_TABLES)
#include "roster/gt3_body_rows.inc"
#endif
    // (H160) the Ford GT90, Ford Street Racing's (scripts/fsr_to_gtcar.py), in the GT4 bodies' frame, its own rim
    {139, "MCLAREN", "gt90", "gt90w", 2.946f, -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, false, +1, 7, nullptr, 0.0f, 0.0f, true, true, 0.015f},
    // (136, the Jaguar XJ220 police car, cut 2026-12-22: cut_cars.inc)
    // (H108) car 113, the Mercedes-Benz 190 E 2.5-16 Evolution II: GT4's mbnz0015 (scripts/gt4_import.py) on the Corvette
    {113, "CORVETTE", "mbnz0015", "mbnz0015w", 2.665f, -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, false, +1, 0, nullptr, 0.0f, 0.0f, true, true, 0.015f},
};
Car *g = &g_cars[0];  // the car being drawn
// (H90, the lead's R1 2026-11-15 20:38: "the rims and even the rubber tyre are clipping the ground") a roster import's
// (rim_911) drawn tyre raised so its bottom is NFS_GT_TYRE_CLEAR (m, default 0.006) above the road its physics wheel (the
// WheelInfo radius, +0x120 + 0x20 i, +0x0C) stands on: by its drawn radius - that radius + the clearance. The older rule
// (dropped by the difference, then 1 cm up) sank the full-size 0.345 tyre ~4 cm into the road. The body goes up the same
// (make_wheels: the arch gap is kept). 0 when the radius is not known
float tyre_up(float drawn_radius, int axle) {
    const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
    float phys = 0;
    if (array >= 0x100000u && array < 0x8000000u) {
        const std::uint32_t r = ps2::ld32(array + static_cast<std::uint32_t>(g->type) * 0x560u + 0x120u + (axle == 0 ? 0u : 2u) * 0x20u + 0x0Cu);
        std::memcpy(&phys, &r, 4);
    }
    static const float clear = [] { const char *e = std::getenv("NFS_GT_TYRE_CLEAR"); return e ? static_cast<float>(std::atof(e)) : 0.006f; }();  // (the lead: 3 mm -> 6 mm, "golden")
    return phys > 0.1f && phys < 1.0f && drawn_radius > 0 ? drawn_radius - phys + clear : 0.0f;
}
float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }
Car *car_of(std::int32_t type) {
    for (Car &c : g_cars)
        if (c.type == type) return &c;
    return nullptr;
}
float tuned(const char *name, float car67) {  // car 67's number, or its NFS_GT3_* variable
    const char *e = g->env ? std::getenv(name) : nullptr;
    return e ? static_cast<float>(std::atof(e)) : car67;
}

// (the lead 2026-11-16: "the reflection of the rear window breaking whenever there is glass behind it like the side glass")
// a GT3 window part holds windows facing several ways (the S4's: side windows with pieces of the screens): one alpha-sorted
// draw with one sort key, its triangles in file order, so a far side window landed over the rear window. Each blended part
// is split by its triangles' facing (the normal's main axis and sign: sides, front, back, roof) into parts of their own,
// each sorted by its own place (put_in: in the NFS glass strips, then in sorted draws of their own)
void split_glass(Body &b, std::int32_t type) {  // (H95: any thread - the car's type passed in, not g's)
    std::vector<Prim> out;
    std::size_t before = 0, after = 0;
    for (Prim &p : b.prims) {
        if (p.mode != 2) {
            out.push_back(std::move(p));
            continue;
        }
        ++before;
        std::vector<std::uint16_t> bins[6];
        for (std::size_t t = 0; t + 2 < p.idx.size(); t += 3) {
            const float *a = &p.v[p.idx[t] * 12u], *b1 = &p.v[p.idx[t + 1] * 12u], *c = &p.v[p.idx[t + 2] * 12u];
            const float u[3] = {b1[0] - a[0], b1[1] - a[1], b1[2] - a[2]}, w[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
            const float n[3] = {u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]};
            int ax = 0;
            for (int k = 1; k < 3; ++k)
                if (std::fabs(n[k]) > std::fabs(n[ax])) ax = k;
            std::vector<std::uint16_t> &bin = bins[ax * 2 + (n[ax] >= 0 ? 1 : 0)];
            bin.insert(bin.end(), {p.idx[t], p.idx[t + 1], p.idx[t + 2]});
        }
        int used = 0;
        for (const auto &bin : bins) used += bin.empty() ? 0 : 1;
        if (used <= 1) {
            out.push_back(std::move(p));
            ++after;
            continue;
        }
        for (auto &bin : bins) {
            if (bin.empty()) continue;
            Prim q;
            q.texture = p.texture, q.mode = p.mode, q.v = p.v, q.idx = std::move(bin);
            out.push_back(std::move(q));
            ++after;
        }
    }
    b.prims = std::move(out);
    if (before) std::fprintf(stderr, "[gt3] car %d's %zu glass parts split by facing into %zu\n", type, before, after);
}

// (H94, the lead 2026-11-16: the GT glass "too reflective and faceted" against the vanilla TS50) NFS's env pass (the
// reflection) is a sphere map worked out per vertex and interpolated: GT3's glass is a few big triangles (the S4's whole
// glass ~50), so the reflection changed at their edges in hard-edged facets. Each blended part's triangles are split at
// their edges' middles until no edge is longer than kGlassEdge (attributes interpolated), and its normals smoothed: the
// mean of the normals at one position. Every GT car but the Porsche (the lead: leave it)
constexpr float kGlassEdge = 0.20f;  // m
void fine_glass(Body &b) {
    for (Prim &p : b.prims) {
        if (p.mode != 2) continue;
        for (int pass = 0; pass < 4; ++pass) {
            std::vector<std::uint16_t> out;
            std::map<std::pair<std::uint16_t, std::uint16_t>, std::uint16_t> mids;
            bool split = false;
            const auto len = [&](std::uint16_t a, std::uint16_t c) {
                const float *x = &p.v[a * 12u], *y = &p.v[c * 12u];
                return native::exact::hypot(x[0] - y[0], x[1] - y[1], x[2] - y[2]);
            };
            const auto mid = [&](std::uint16_t a, std::uint16_t c) -> std::uint16_t {
                const auto key = std::make_pair(std::min(a, c), std::max(a, c));
                if (const auto it = mids.find(key); it != mids.end()) return it->second;
                const std::size_t n = p.v.size() / 12;
                if (n >= 65535) return a;
                for (int f = 0; f < 12; ++f) p.v.push_back(0.5f * (p.v[a * 12u + f] + p.v[c * 12u + f]));
                return mids[key] = static_cast<std::uint16_t>(n);
            };
            for (std::size_t t = 0; t + 2 < p.idx.size(); t += 3) {
                const std::uint16_t a = p.idx[t], b2 = p.idx[t + 1], c = p.idx[t + 2];
                if (std::max({len(a, b2), len(b2, c), len(c, a)}) <= kGlassEdge || p.v.size() / 12 > 60000) {
                    out.insert(out.end(), {a, b2, c});
                    continue;
                }
                split = true;
                const std::uint16_t ab = mid(a, b2), bc = mid(b2, c), ca = mid(c, a);
                out.insert(out.end(), {a, ab, ca, ab, b2, bc, ca, bc, c, ab, bc, ca});
            }
            p.idx = std::move(out);
            if (!split) break;
        }
        // smooth normals: per position, the mean (normalised)
        std::map<std::array<int, 3>, std::array<float, 3>> sum;
        const auto key = [&](std::size_t k) { return std::array<int, 3>{static_cast<int>(std::lround(p.v[k * 12] * 1000)), static_cast<int>(std::lround(p.v[k * 12 + 1] * 1000)), static_cast<int>(std::lround(p.v[k * 12 + 2] * 1000))}; };
        for (std::size_t k = 0; k < p.v.size() / 12; ++k) {
            auto &s3 = sum[key(k)];
            for (int c = 0; c < 3; ++c) s3[static_cast<std::size_t>(c)] += p.v[k * 12 + 3 + c];
        }
        for (std::size_t k = 0; k < p.v.size() / 12; ++k) {
            const auto &s3 = sum[key(k)];
            const float l = native::exact::hypot(s3[0], s3[1], s3[2]);
            if (l > 1e-6f)
                for (int c = 0; c < 3; ++c) p.v[k * 12 + 3 + c] = s3[static_cast<std::size_t>(c)] / l;
        }
    }
}

// (H95, the lead 2026-11-16: the car select slowed on the first scroll through: each GT body, files up to 54 MB, read and
// decoded on the game thread at its first draw) a background loader: the car select names the cars round the cursor
// (prefetch, new_cars.cpp), a worker thread reads them (load(): the file only, no guest memory) into a Body handed over
// to ensure_loaded(); a car not ready by then is loaded at once as before. Logs each load's ms and whether it was ready
double body_mb(const Body &b);  // below
struct RimFile {  // (a GT4 rim file, rim_body; here for the loader)
    std::string id;
    Body body;
    bool ok = false;
};
std::unique_ptr<RimFile> read_rim(const std::string &id);  // below
struct Loaded {
    Body body;
    bool ok = false;
    double ms = 0;
    // (2026-12-14) the car's own plate (plates/<type>.plt), read with the body: plate_part read it at the car's first
    // plate, in the race - one read() of 110 ms on the game thread (the lead's stall near frame 558; the flight recorder)
    std::vector<std::uint8_t> plate_rgba;
    std::uint16_t plate_w = 0, plate_h = 0;
};
// the car's own plate file (136, the XJ220 police car: car 109's plate): false when there is none
bool read_plate(std::int32_t type, std::vector<std::uint8_t> &rgba, std::uint16_t &w, std::uint16_t &h) {
    std::ifstream f(exports_dir() + "plates/" + std::to_string(type == 136 ? 109 : type) + ".plt", std::ios::binary);
    char magic[4] = {};
    std::uint16_t wh[2] = {};
    if (!(f.read(magic, 4) && std::memcmp(magic, "PLT1", 4) == 0 && f.read(reinterpret_cast<char *>(wh), 4) && wh[0] && wh[1])) return false;
    rgba.resize(static_cast<std::size_t>(wh[0]) * wh[1] * 4);
    if (!f.read(reinterpret_cast<char *>(rgba.data()), static_cast<std::streamsize>(rgba.size()))) return false;
    w = wh[0], h = wh[1];
    return true;
}
struct Loader {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::int32_t> queue;
    std::map<std::int32_t, std::unique_ptr<Loaded>> ready;
    std::int32_t reading = -1;       // the car being read now
    std::deque<std::string> rims;    // (rims to read: the cars' default / chosen GT4 rims)
    std::map<std::string, std::unique_ptr<RimFile>> ready_rims;
    std::string reading_rim;
    // (GT4's colours) paints to unpack: (car, paint, its compressed textures); unpacked: (car, paint) -> (texture, image)
    struct PaintJob {
        std::int32_t type;
        int paint;
        std::shared_ptr<const std::vector<Body::PaintTex>> src;
    };
    std::deque<PaintJob> paint_jobs;
    std::pair<std::int32_t, int> unpacking{-1, -1};  // (the paint the loader unpacks now: not queued again meanwhile)
    std::map<std::pair<std::int32_t, int>, std::vector<std::pair<std::uint32_t, std::shared_ptr<PreparedTexture>>>> paint_done;
    bool started = false;
};
// (never destroyed - as compose's builder: the loader thread sleeps on its condition variable to the end, and destroying
// a condition variable a thread waits on blocked the program's exit for good: headless runs hung after their last frame)
Loader &g_loader = *new Loader;
Car *car_of(std::int32_t type);
// (H95) each paint's swatch colour: the median (by luma) of its texels that another paint has different (the painted
// surface, its shading included); 0xBBGGRR, -1 none. Body data only: the loader thread works it out with the body
std::vector<std::int64_t> paint_medians(const Body &body, std::int32_t type) {
    if (body.paints.size() < 2) return {};
    std::vector<std::int64_t> cache(body.paints.size(), -1);
    for (std::size_t p = 0; p < body.paints.size(); ++p) {
        // the paint's texels that another paint has different: the painted surface, its shading included
        const std::vector<TextureRef> &mine = body.paints[p], &other = body.paints[p == 0 ? 1 : 0];
        std::vector<std::uint32_t> px;
        for (std::size_t t = 0; t < mine.size() && t < other.size(); ++t) {
            if (mine[t] == other[t] || !mine[t] || !other[t]) continue;
            const auto &a = mine[t]->image, &b = other[t]->image;
            if (a.width != b.width || a.height != b.height || a.rgba.size() != b.rgba.size()) continue;
            for (std::size_t k = 0; k + 3 < a.rgba.size(); k += 4) {
                const int d = std::abs(a.rgba[k] - b.rgba[k]) + std::abs(a.rgba[k + 1] - b.rgba[k + 1]) + std::abs(a.rgba[k + 2] - b.rgba[k + 2]);
                if (d > 12 && a.rgba[k + 3] > 0) px.push_back(a.rgba[k] | a.rgba[k + 1] << 8 | a.rgba[k + 2] << 16);
            }
        }
        if (px.empty()) continue;
        const auto luma = [](std::uint32_t c) { return 2 * (c & 0xFF) + 5 * (c >> 8 & 0xFF) + (c >> 16 & 0xFF); };
        std::nth_element(px.begin(), px.begin() + static_cast<std::ptrdiff_t>(px.size() / 2), px.end(),
                         [&](std::uint32_t x, std::uint32_t y) { return luma(x) < luma(y); });
        cache[p] = px[px.size() / 2];
        std::fprintf(stderr, "[gt3] car %d paint %zu's colour from its own texels: #%02X%02X%02X (median of %zu)\n", type, p, static_cast<unsigned>(cache[p] & 0xFF),
                     static_cast<unsigned>(cache[p] >> 8 & 0xFF), static_cast<unsigned>(cache[p] >> 16 & 0xFF), px.size());
    }
    return cache;
}

// (the lead 2026-11-18: "car models that are in both games, we change it to the GT4 model? lets start with one model first, keep
// both models and compare their sizes ... The GT3 models are like perfect size for the vanilla game") a GT3 car's body taken
// from GT4's model of the same car: GT4's bodies are ~4.8 % bigger every way than GT3's (the Supra RZ: 4.729 x 2.017 x 1.201 m
// against GT3's 4.510 x 1.924 x 1.146; every GT4 import 1.5-5.3 % longer than GT4's own CHASSIS length), GT3's the real size.
// (later the same day gt4_import.py exports GT4 bodies at the real length, CHASSIS: the Supra 4.520, so k is GT3 4.510 / 4.520)
// kGt4Bodies (2026-11-19: on by default; NFS_GT4_SWAP=0 off): each car's body read from GT4's export (scripts/gt4_import.py: its pass list file with
// NFS_GT_NATIVE=1), turned to GT3's way round (GT4's nose +z, GT3's -z: 180 degrees about up) and scaled to the GT3 body's
// length, so everything else stays the GT3 car's: its wheels, the fit page's values (the lead's tuning), nose, rim, physics.
struct Gt4Body {
    std::int32_t type;
    const char *id;  // exports/<id>/ (gt4_import.py)
    float k;         // the GT3 body's length / GT4's (both files measured)
};
constexpr Gt4Body kGt4Bodies[] = {
    {82, "toyt0006", 4.510f / 4.520f},  // Toyota Supra RZ: GT4 supra_rz_97 for GT3's ty0110
    // (step 3, 2026-11-19: the GT3 roster cars with a GT4 model; k = the GT3 body's length / GT4's real length, CHASSIS)
    {68, "pgni0004", 4.383f / 4.395f},  // Pagani Zonda C12S: GT4 zonda_c12s_00 for GT3's pg0002
    {78, "mbnz0011", 3.979f / 3.995f},  // Mercedes-Benz SLK 230 Kompressor: GT4 slk230_komp_98 for GT3's mb0007
    {79, "lotu0003", 3.708f / 3.726f},  // Lotus Elise Sport 190: GT4 elise_190_98 for GT3's lo0009
    {86, "hond0051", 4.120f / 4.135f},  // Honda S2000 Type V: GT4 s2000_typev_us_00 for GT3's ho1093
    {92, "re__0006", 3.801f / 3.803f},  // Renault Clio Sport V6: GT4 clio_sport_v6_00 for GT3's re0011
    {99, "lotu0006", 4.332f / 4.369f},  // Lotus Esprit Sport 350: GT4 esprit_sport350_00 for GT3's lo0017
    {101, "subr0019", 4.352f / 4.365f},  // Subaru Impreza 22B: GT4 impreza_22b_98 for GT3's sb0007
    {102, "hond0004", 4.374f / 4.430f},  // Honda NSX Type S Zero: GT4 nsx_s_zero_97 for GT3's ho0064
    {104, "tvr_0002", 4.206f / 4.235f},  // TVR Tuscan Speed 6: GT4 tuscan_speed6_00 for GT3's tv0017
    {105, "nism0004", 4.598f / 4.600f},  // Nismo Skyline GT-R R-Tune: GT4 r34_gtr_rtune_99 for GT3's nm0006
    {106, "nism0002", 4.668f / 4.675f},  // Nismo 400R: GT4 nismo400r_96 for GT3's nm0003
    {108, "ruf_0002", 4.287f / 4.290f},  // RUF CTR2: GT4 ctr2_96 for GT3's ru0003
    {109, "jagu0004", 4.929f / 4.860f},  // Jaguar XJ220: GT4 xj220_gt_road_92 for GT3's ja0003
    {110, "dodg0004", 4.684f / 4.902f},  // Dodge Viper GTS-R Concept: GT4 viper_gtsr_00 for GT3's do0020
};
// (step 3 of the lead's order, 2026-11-19: "the 911 GT3 stays as is, others are updated") every GT3 car with a GT4 model wears
// GT4's body (its colours, lamps, night parts) on the GT3 car's wheels and the lead's GT3 fit; NFS_GT4_SWAP=0: the GT3 bodies
const Gt4Body *gt4_body(std::int32_t type) {
    static const bool on = [] { const char *e = std::getenv("NFS_GT4_SWAP"); return !(e && *e == '0'); }();
    if (!on) return nullptr;
    for (const Gt4Body &b : kGt4Bodies)
        if (b.type == type) return &b;
    return nullptr;
}

// (H160, NATIVE_ADDON_CARS_PLAN.md "The game's body damage", CAR_VIEWER_PLAN.md section 5) the damage the HP2 way: exports/<code>/<code>_DAMAGE.bin, the lead's from
// the car viewer, has the game's own BodyDamageKey for each vertex of the body file (zone bits 3-7, dent bits 14-31 signed x 0.02 m in the file's axes) and a scuff
// weight. Given to the parts as the file has them, before any is left out. NFS_GT_DAMAGE=0: off; NFS_GT_DAMAGE_TEST_FILE=1: copy_dents.py's _DAMAGE_test.bin
bool read_dents(std::int32_t type, const std::string &body_file, Body &b) {
    static const bool off = [] { const char *e = std::getenv("NFS_GT_DAMAGE"); return e && *e == '0'; }();
    const std::size_t stem = body_file.rfind("_body");
    if (off || stem == std::string::npos) return false;
    const char *test = std::getenv("NFS_GT_DAMAGE_TEST_FILE");
    const std::string path = body_file.substr(0, stem) + (test && *test == '1' ? "_DAMAGE_test.bin" : "_DAMAGE.bin");
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    const std::vector<std::uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::size_t count = 0;
    for (const Prim &p : b.prims) count += p.v.size() / 12;
    std::uint32_t said = 0;
    if (d.size() >= 12) std::memcpy(&said, d.data() + 8, 4);
    const std::size_t end = 12 + 4 * count;
    if (said != count || d.size() < end || std::memcmp(d.data(), "NFSDMG01", 8) != 0) {
        std::fprintf(stderr, "[gt3] car %d's damage %s: of another body (%u vertices, the body has %zu), not used\n", type, path.c_str(), said, count);
        return false;
    }
    const bool scuffs = d.size() >= end + 4 + count && std::memcmp(d.data() + end, "SCUF", 4) == 0;
    std::size_t first = 0;
    for (Prim &p : b.prims) {
        const std::size_t n = p.v.size() / 12;
        p.dents.resize(n);
        if (n) std::memcpy(p.dents.data(), d.data() + 12 + 4 * first, 4 * n);
        if (scuffs) p.scuff.assign(d.begin() + static_cast<std::ptrdiff_t>(end + 4 + first), d.begin() + static_cast<std::ptrdiff_t>(end + 4 + first + n));
        first += n;
    }
    std::fprintf(stderr, "[gt3] car %d's damage: %s (%zu vertices%s)\n", type, path.c_str(), count, scuffs ? ", scuffs" : "");
    return b.damage = true;
}
// a police car on a GT body (the lead 2026-12-16: "police cars share their counterpart's damage"): its body file is the road car's re-laid, so each vertex takes the dent
// of the road body's nearest one (the same place; the added parts - the roof bar, the push bar, the plate - of the body by them)
bool read_dents_of(std::int32_t type, const std::string &road_file, Body &b) {
    Body road;
    if (!load(road, road_file) || !read_dents(type, road_file, road)) return false;
    struct Point { float x, y, z; std::uint32_t dent; std::uint8_t scuff; };
    std::vector<Point> points;
    for (const Prim &p : road.prims)
        for (std::size_t i = 0; i < p.dents.size(); ++i) points.push_back({p.v[12 * i], p.v[12 * i + 1], p.v[12 * i + 2], p.dents[i], p.scuff.empty() ? std::uint8_t{0} : p.scuff[i]});
    if (points.empty()) return false;
    std::sort(points.begin(), points.end(), [](const Point &a, const Point &c) { return a.z < c.z; });
    std::size_t count = 0, same = 0;
    for (Prim &p : b.prims) {
        const std::size_t n = p.v.size() / 12;
        p.dents.resize(n), p.scuff.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const float *v = &p.v[12 * i];
            float best = 1e9f;
            const Point *at = nullptr;
            const auto take = [&](const Point &q) {  // false: no nearer one can follow this way
                const float dz = q.z - v[2];
                if (dz * dz >= best) return false;
                const float dx = q.x - v[0], dy = q.y - v[1], e = dx * dx + dy * dy + dz * dz;
                if (e < best) best = e, at = &q;
                return true;
            };
            const auto mid = std::lower_bound(points.begin(), points.end(), v[2], [](const Point &q, float z) { return q.z < z; });
            for (auto q = mid; q != points.end() && take(*q); ++q) {}
            for (auto q = mid; q != points.begin() && take(*std::prev(q)); --q) {}
            p.dents[i] = at->dent, p.scuff[i] = at->scuff;
            ++count, same += best <= 1e-6f;
        }
    }
    std::fprintf(stderr, "[gt3] car %d wears its road car's damage: %zu of %zu vertices at the same place, the rest by the nearest\n", type, same, count);
    return b.damage = true;
}

// (the lead 2026-12-17: "yes, add the dim tail lights at 40%") the tail lamps' middle state - lights on, the pedal up - for a body without one: GT4's cars have it (the
// night parts at the back), the GT90 (139) and the R-Tune (105) only unlit (branch 4) and lit (8) parts. Each unlit part gets its texture again with 40 % of the way
// to the lit one, triangle by triangle: the two are cut and laid out on their textures differently. NFS_TAIL_DIM=<share>, 0 off
void dim_tails(Body &b, std::int32_t type) {
    const float share = tail_dim_share();
    if (!b.gtcar || share <= 0.0f) return;
    struct Tri { const Prim *p; std::size_t at; };
    const auto corner = [](const Prim &p, std::size_t at, int k) { return &p.v[static_cast<std::size_t>(p.idx[at + static_cast<std::size_t>(k)]) * 12u]; };
    std::vector<Tri> lit;
    bool unlit = false;
    for (const Prim &p : b.prims) {
        if (p.gt_pass != 0 && p.gt_pass != 1) continue;
        float z = 0;
        for (std::size_t k = 2; k < p.v.size(); k += 12) z += p.v[k];
        if (z <= 0) continue;  // (the nose is -z)
        if ((p.gt_branch & 2) && !(p.gt_branch & (1 | 8))) return;  // (GT4's own)
        unlit = unlit || (p.gt_branch & 4);
        if ((p.gt_branch & 8) && p.texture >= 0 && static_cast<std::size_t>(p.texture) < b.textures.size())
            for (std::size_t t = 0; t + 2 < p.idx.size(); t += 3) lit.push_back({&p, t});
    }
    if (!unlit || lit.empty()) return;
    int made = 0, missed = 0;
    for (Prim &p : b.prims) {
        if (!(p.gt_branch & 4) || (p.gt_pass != 0 && p.gt_pass != 1) || p.texture < 0 || static_cast<std::size_t>(p.texture) >= b.textures.size()) continue;
        const TextureRef base = b.textures[static_cast<std::size_t>(p.texture)];
        auto dim = std::make_shared<PreparedTexture>(*base);
        dim->gpu_group = nullptr;
        const int w = base->image.width, h = base->image.height;
        const auto wrap = [](int v, int n) { v %= n; return v < 0 ? v + n : v; };
        for (std::size_t t = 0; t + 2 < p.idx.size(); t += 3) {
            const Tri *best = nullptr;
            int turn = 0;
            float d0 = 0.03f;  // (the three corners together: metres)
            for (const Tri &l : lit)
                for (int r = 0; r < 3; ++r) {
                    float d = 0;
                    for (int k = 0; k < 3; ++k) {
                        const float *a = corner(p, t, k), *q = corner(*l.p, l.at, (k + r) % 3);
                        d += native::exact::hypot(a[0] - q[0], a[1] - q[1], a[2] - q[2]);
                    }
                    if (d < d0) d0 = d, best = &l, turn = r;
                }
            if (!best) {
                ++missed;
                continue;
            }
            const DecodedTexture &on = b.textures[static_cast<std::size_t>(best->p->texture)]->image;
            float uv[3][2], to[3][2];
            for (int k = 0; k < 3; ++k) {
                const float *a = corner(p, t, k), *q = corner(*best->p, best->at, (k + turn) % 3);
                uv[k][0] = a[6] * static_cast<float>(w) - 0.5f, uv[k][1] = a[7] * static_cast<float>(h) - 0.5f;
                to[k][0] = q[6] * static_cast<float>(on.width) - 0.5f, to[k][1] = q[7] * static_cast<float>(on.height) - 0.5f;
            }
            const float area = (uv[1][0] - uv[0][0]) * (uv[2][1] - uv[0][1]) - (uv[2][0] - uv[0][0]) * (uv[1][1] - uv[0][1]);
            if (std::fabs(area) < 1e-4f) continue;
            const int x0 = static_cast<int>(std::floor(std::min({uv[0][0], uv[1][0], uv[2][0]}))) - 1, x1 = static_cast<int>(std::ceil(std::max({uv[0][0], uv[1][0], uv[2][0]}))) + 1;
            const int y0 = static_cast<int>(std::floor(std::min({uv[0][1], uv[1][1], uv[2][1]}))) - 1, y1 = static_cast<int>(std::ceil(std::max({uv[0][1], uv[1][1], uv[2][1]}))) + 1;
            if (x1 - x0 > 4 * w || y1 - y0 > 4 * h) continue;
            float edge = 0;
            for (int k = 0; k < 3; ++k) edge = std::max(edge, native::exact::hypot(uv[(k + 1) % 3][0] - uv[k][0], uv[(k + 1) % 3][1] - uv[k][1]));
            const float over = -edge / std::fabs(area);  // (a texel past each edge: the filtering)
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const float px = static_cast<float>(x), py = static_cast<float>(y);
                    const float f1 = ((px - uv[0][0]) * (uv[2][1] - uv[0][1]) - (uv[2][0] - uv[0][0]) * (py - uv[0][1])) / area;
                    const float f2 = ((uv[1][0] - uv[0][0]) * (py - uv[0][1]) - (px - uv[0][0]) * (uv[1][1] - uv[0][1])) / area, f0 = 1.0f - f1 - f2;
                    if (f0 < over || f1 < over || f2 < over) continue;
                    const int u = wrap(static_cast<int>(std::floor(f0 * to[0][0] + f1 * to[1][0] + f2 * to[2][0] + 0.5f)), on.width);
                    const int v = wrap(static_cast<int>(std::floor(f0 * to[0][1] + f1 * to[1][1] + f2 * to[2][1] + 0.5f)), on.height);
                    const std::size_t at = (static_cast<std::size_t>(wrap(y, h)) * static_cast<std::size_t>(w) + static_cast<std::size_t>(wrap(x, w))) * 4u;
                    const std::size_t from = (static_cast<std::size_t>(v) * static_cast<std::size_t>(on.width) + static_cast<std::size_t>(u)) * 4u;
                    for (std::size_t c = 0; c < 3; ++c) {
                        const float a = static_cast<float>(base->image.rgba[at + c]);
                        dim->image.rgba[at + c] = static_cast<std::uint8_t>(a + share * (static_cast<float>(on.rgba[from + c]) - a) + 0.5f);
                    }
                }
        }
        p.dim = std::move(dim), ++made;
    }
    std::fprintf(stderr, "[gt3] car %d: %d dim tail lamp textures made (%.0f %%; %d triangles without a lit one)\n", type, made, static_cast<double>(share * 100.0f), missed);
}

bool read_body(Car &c, Body &b) {  // (any thread: the car's id / env / type are constant)
    const Gt4Body *g4 = gt4_body(c.type);
    // (a police car on a GT body: the livery editor's body file, the paint on its skin, when there is one)
    const std::string cop = native::cop_skins::gt_body_file(c.type);
    const bool ok = load(b, cop.empty() ? body_path(g4 ? g4->id : c.id, c.env) : cop);
    if (!cop.empty()) std::fprintf(stderr, "[gt3] car %d's body: the police body file %s%s\n", c.type, cop.c_str(), ok ? "" : " (NOT read)");
    if (ok) {
        const std::string road = body_path(g4 ? g4->id : c.id, c.env);
        cop.empty() ? read_dents(c.type, road, b) : read_dents_of(c.type, road, b);
        if (g4) b.dent_xz = -g4->k, b.dent_y = g4->k;  // (the body turned and scaled below)
        dim_tails(b, c.type);
    }
    // (the lead 2026-11-18: "for the E55 it was beautiful in the front before. revert it just for the E55") the E 55 (124)
    // keeps the light sources at its lamp parts (place_flares' roles), no lamp table, no extra flares
    if (ok && c.type != 124) {  // (the light sources) GT4's lamp table, when the export has one
        std::ifstream f(exports_dir() + (g4 ? g4->id : c.id) + "/lamps.txt");
        std::string kind;
        float x, y, z;
        while (f >> kind >> x >> y >> z) {
            const int k = kind == "head" ? 1 : kind == "tail" ? 2 : kind == "brake" ? 3 : kind == "headlow" ? 4 : 0;
            if (kind == "eyes") b.lamp_eyes = true;
            if (g4) x *= -g4->k, y *= g4->k, z *= -g4->k;  // (the GT4 body turned and scaled as the body below)
            if (k) b.lamps.push_back({k, {x, y, z}});
        }
        // (M-100, the 911 GT3) GT3's GTCI lamp points sit inside the lamp housing (a tail lamp 2 cm under its lens): the light
        // source hidden by the body. A GT3 body's lamp moved out along the car to the outermost body point within 6 cm of it
        // across (the lamp table: x / z turned, nose +z; the body file's nose -z)
        // (the lead's F9s 2026-12-13 10:30, the Vantage / ZR-1 / SL 55: head glints at the bumper) only a GT3 body file: on a GT4
        // import's pass-list body (its table: GT4's lamp positions, at the lamps) this moved a head lamp to the NOSE - any body
        // point within 6 cm across, however far ahead (the ZR-1's left lamp 46 cm forward, the SL 55's 38, two of the
        // Vantage's three 45) - unseen while the head glows sat at the lit parts' middle
        if (!g4 && !b.gtcar)
            for (auto &[k, p] : b.lamps) {
                const float fx = -p[0], fy = p[1], fz = -p[2];
                float out = fz;
                for (const Prim &q : b.prims)
                    for (std::size_t i = 0; i + 2 < q.v.size(); i += 12)
                        if (std::fabs(q.v[i] - fx) < 0.06f && std::fabs(q.v[i + 1] - fy) < 0.06f && (fz > 0 ? q.v[i + 2] > out : q.v[i + 2] < out))
                            out = q.v[i + 2];
                p[2] = -(out + (fz > 0 ? 1.0f : -1.0f) * (std::getenv("NFS_GT3_LAMP_OUT") ? static_cast<float>(std::atof(std::getenv("NFS_GT3_LAMP_OUT"))) : 0.04f));  // (just proud of the lens)
            }
    }
    if (ok) {  // (the backfire)
        std::ifstream f(exports_dir() + (g4 ? g4->id : c.id) + "/exhaust.txt");
        std::array<float, 6> e;
        while (f >> e[0] >> e[1] >> e[2] >> e[3] >> e[4] >> e[5]) {
            if (g4) e[0] *= -g4->k, e[1] *= g4->k, e[2] *= -g4->k, e[3] = -e[3], e[5] = -e[5];
            b.exhausts.push_back(e);
        }
    }
    static const bool plates_on = [] { const char *e = std::getenv("NFS_GT_PLATES"); return !(e && *e == '0'); }();
    if (ok && plates_on) {  // (GT4's own plates: hidden, HP2's put where they sat - plate_part)
        const std::string plates_path = exports_dir() + (g4 ? g4->id : c.id) + "/plates.txt";
        std::error_code plates_ec;
        c.plates_when = std::filesystem::last_write_time(plates_path, plates_ec);  // (poll_plates: read again when it changes)
        std::ifstream f(plates_path);
        std::string kind;
        std::vector<int> hide;
        while (f >> kind) {
            if (kind == "hide") {
                int t = -1;
                if (f >> t) hide.push_back(t);
            } else if (kind == "plate") {
                std::array<float, 8> q{};
                for (float &v : q) f >> v;
                if (!f) break;
                if (g4) q[0] *= -g4->k, q[1] *= g4->k, q[2] *= -g4->k, q[3] = -q[3], q[5] = -q[5], q[6] *= g4->k, q[7] *= g4->k;
                b.gt_plates.push_back(q);
            } else break;
        }
        if (!hide.empty()) {
            const std::size_t before = b.prims.size();
            std::erase_if(b.prims, [&](const Prim &p) { return std::find(hide.begin(), hide.end(), p.texture) != hide.end(); });
            std::fprintf(stderr, "[gt3] car %d: the GT body's own plates left out (%zu parts), %zu plate places\n", c.type, before - b.prims.size(), b.gt_plates.size());
        }
    }
    if (ok && g4) {
        for (Prim &p : b.prims)
            for (std::size_t k = 0; k + 12 <= p.v.size(); k += 12) {
                p.v[k] *= -g4->k, p.v[k + 1] *= g4->k, p.v[k + 2] *= -g4->k;  // x, z turned round; all scaled
                p.v[k + 3] = -p.v[k + 3], p.v[k + 5] = -p.v[k + 5];          // the normals turned with it
            }
        std::fprintf(stderr, "[gt3] car %d's body: GT4's %s (NFS_GT4_SWAP=0: GT3's), turned round and scaled x %.4f to the GT3 body's length\n", c.type, g4->id, g4->k);
    }
    if (ok && c.type != kGt3 && !b.gtcar) split_glass(b, c.type), fine_glass(b);  // (the Porsche: as it was, the lead; a pass list as it is)
    if (ok) b.paint_rgb = paint_medians(b, c.type);
    return ok;
}
void loader_thread() {
    for (;;) {
        std::int32_t type = -1;
        std::string rim;
        bool is_rim = false;
        {
            std::unique_lock<std::mutex> hold(g_loader.m);
            g_loader.cv.wait(hold, [] { return !g_loader.queue.empty() || !g_loader.rims.empty() || !g_loader.paint_jobs.empty(); });
            if (!g_loader.paint_jobs.empty() && g_loader.queue.empty()) {  // (GT4's colours: after the bodies waiting)
                Loader::PaintJob job = std::move(g_loader.paint_jobs.front());
                g_loader.paint_jobs.pop_front();
                g_loader.unpacking = {job.type, job.paint};
                hold.unlock();
                const auto t0 = std::chrono::steady_clock::now();
                std::vector<std::pair<std::uint32_t, std::shared_ptr<PreparedTexture>>> out;
                std::size_t bytes = 0;
                for (const Body::PaintTex &t : *job.src) {
                    std::vector<std::uint8_t> px(static_cast<std::size_t>(t.w) * t.h * 4);
                    uLongf len = static_cast<uLongf>(px.size());
                    if (uncompress(px.data(), &len, t.blob.data(), static_cast<uLong>(t.blob.size())) != Z_OK || len != px.size()) continue;
                    bytes += px.size();
                    out.push_back({t.index, texture_from(px, 0, t.w, t.h)});
                }
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                std::fprintf(stderr, "[gt3] loader: car %d's paint %d unpacked (%zu textures, %.0f MB) in %.0f ms\n", job.type, job.paint, out.size(),
                             static_cast<double>(bytes) / 1e6, ms);
                std::lock_guard<std::mutex> again(g_loader.m);
                g_loader.paint_done[{job.type, job.paint}] = std::move(out);
                g_loader.unpacking = {-1, -1};
                continue;
            }
            if (!g_loader.queue.empty()) {
                type = g_loader.queue.front();
                g_loader.queue.pop_front();
                g_loader.reading = type;
            } else {
                rim = g_loader.rims.front(), is_rim = true;
                g_loader.rims.pop_front();
                g_loader.reading_rim = rim;
            }
        }
        if (is_rim) {
            std::unique_ptr<RimFile> r = read_rim(rim);
            std::lock_guard<std::mutex> hold(g_loader.m);
            g_loader.ready_rims[rim] = std::move(r);
            g_loader.reading_rim.clear();
            continue;
        }
        auto l = std::make_unique<Loaded>();
        const auto t0 = std::chrono::steady_clock::now();
        if (Car *c = car_of(type)) l->ok = read_body(*c, l->body);
        read_plate(type, l->plate_rgba, l->plate_w, l->plate_h);
        l->ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::lock_guard<std::mutex> hold(g_loader.m);
        std::fprintf(stderr, "[gt3] loader: car %d's body read in %.0f ms (%.0f MB)\n", type, l->ms, body_mb(l->body));
        g_loader.ready[type] = std::move(l);
        g_loader.reading = -1;
    }
}

std::unique_ptr<RimFile> take_ready_rim(const std::string &id) {
    std::lock_guard<std::mutex> hold(g_loader.m);
    g_loader.rims.erase(std::remove(g_loader.rims.begin(), g_loader.rims.end(), id), g_loader.rims.end());
    const auto it = g_loader.ready_rims.find(id);
    if (it == g_loader.ready_rims.end()) return nullptr;
    std::unique_ptr<RimFile> r = std::move(it->second);
    g_loader.ready_rims.erase(it);
    return r;
}
void look_at_car_lights(Car &c);  // (below, with poll_lights)

bool ensure_loaded() {
    if (!g->tried) {
        g->tried = true;
        std::unique_ptr<Loaded> l;
        {
            std::lock_guard<std::mutex> hold(g_loader.m);
            const auto it = g_loader.ready.find(g->type);
            if (it != g_loader.ready.end()) l = std::move(it->second), g_loader.ready.erase(it);
            g_loader.queue.erase(std::remove(g_loader.queue.begin(), g_loader.queue.end(), g->type), g_loader.queue.end());
        }
        const auto t0 = std::chrono::steady_clock::now();
        if (l) g->body = std::move(l->body), g->loaded = l->ok;
        else g->loaded = read_body(*g, g->body);
        // (the lead, 2026-12-22: "the old headlights load first and then the new ones I made in workbench load ... for a split second") its
        // lights file with the body, not at poll_lights' next look half a second later
        if (g->loaded) look_at_car_lights(*g);
        if (g->plate_state == 0) {  // (its plate with it: never read in the race)
            if (l && l->plate_w) g->plate_rgba = std::move(l->plate_rgba), g->plate_w = l->plate_w, g->plate_h = l->plate_h, g->plate_state = 1;
            else g->plate_state = !l && read_plate(g->type, g->plate_rgba, g->plate_w, g->plate_h) ? 1 : -1;
        }
        // (H95) its textures (every paint's) to the upload thread now, not at the first draw
        if (g->loaded) {
            for (const TextureRef &t : g->body.textures) native::upload_ahead(nullptr, t);
            for (const auto &list : g->body.paints)
                for (std::size_t k = 0; k < list.size() && k < g->body.textures.size(); ++k)
                    if (list[k] != g->body.textures[k]) native::upload_ahead(nullptr, list[k]);
        }
        const double now_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr, "[gt3] car %d's body %s (%.0f ms on the game thread%s)\n", g->type, l ? "ready from the loader" : "NOT ready: loaded now",
                     now_ms, l ? (", " + std::to_string(static_cast<int>(l->ms)) + " ms in the loader").c_str() : "");
        std::size_t tris = 0;
        for (const Prim &p : g->body.prims) tris += p.idx.size() / 3;
        if (g->loaded) std::fprintf(stderr, "[gt3] car %d's GT3 body from %s: %zu parts, %zu triangles, %zu textures, %zu paints\n", g->type, body_path(gt4_body(g->type) ? gt4_body(g->type)->id : g->id, g->env).c_str(), g->body.prims.size(), tris,
                                   g->body.textures.size(), g->body.paints.size());
        else std::fprintf(stderr, "[gt3] no GT3 body at %s: car %d keeps its NFS model car's body\n", body_path(g->id, g->env).c_str(), g->type);
    }
    return g->loaded;
}

std::string solid_name(std::uint32_t solid) {
    std::string s;
    for (int i = 0; i < 24; ++i) {
        const char c = static_cast<char>(guest::eSolid{solid}.Name(i));
        if (!c) break;
        s += c;
    }
    return s;
}

// a GT3 vertex in the renderer's form (position / normal already in the 911's model space)
Vertex vertex_of(const Prim &p, std::size_t k, const float *pos, const float *n, float bright = 1.0f) {
    Vertex v{};
    v.x = pos[0], v.y = pos[1], v.z = pos[2];
    v.nx = static_cast<std::int8_t>(std::clamp(n[0] * 127.0f, -127.0f, 127.0f));
    v.ny = static_cast<std::int8_t>(std::clamp(n[1] * 127.0f, -127.0f, 127.0f));
    v.nz = static_cast<std::int8_t>(std::clamp(n[2] * 127.0f, -127.0f, 127.0f));
    v.s = p.v[k + 6], v.t = p.v[k + 7];
    // prelit colour: the renderer's 0x80 = 1.0 (as a 5551 colour's 16/31); GT3's vertex colour on top
    v.r = static_cast<std::uint8_t>(std::min(255.0f, p.v[k + 8] * 128.0f * bright));
    v.g = static_cast<std::uint8_t>(std::min(255.0f, p.v[k + 9] * 128.0f * bright));
    v.b = static_cast<std::uint8_t>(std::min(255.0f, p.v[k + 10] * 128.0f * bright));
    v.a = 0x80;
    // (H94) GT glass keeps GT3's own per-vertex alpha (0..253: its panes fade towards their edges; drawn at full the windows
    // were nearly opaque, little of the cabin seen, the lead's R1s vs the TS50). Not the Porsche
    if (p.mode == 2 && g->type != kGt3) v.a = static_cast<std::uint8_t>(std::clamp(p.v[k + 11] * 128.0f, 0.0f, 128.0f));
    return v;
}

std::size_t g_first_entry_base = 0;

// (H160) the NFS body as it was before its first dent: the game's damage rewrites the solid's vertices in place, and a GT body fitted to a crumpled model car sat 10 - 20 cm
// off its wheels (the XJ220 at NFS_DAMAGE_TEST=1; a refit from gt_fit.txt while the car is damaged too). Kept by the solid's name at the damage hook
std::mutex g_rest_lock;
std::map<std::uint32_t, std::shared_ptr<const SolidMesh>> g_rest;
std::shared_ptr<const SolidMesh> donor_at_rest(std::uint32_t solid) {
    const std::uint32_t name = guest::eSolid{solid}.NameHash();
    {
        std::lock_guard<std::mutex> hold(g_rest_lock);
        if (const auto it = g_rest.find(name); it != g_rest.end()) return it->second;
    }
    return std::make_shared<const SolidMesh>(decode_solid(guest::eSolid{solid}));
}

MeshRef fitted(std::uint32_t body_a) {
    if (g->mesh) return g->mesh;
    const std::shared_ptr<const SolidMesh> rest = donor_at_rest(body_a);
    const SolidMesh &nfs = *rest;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (const StripMesh &s : nfs.strips)
        for (const Vertex &v : s.vertices) {
            const float p[3] = {v.x, v.y, v.z};
            for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]);
        }
    if (lo[0] > hi[0]) return nullptr;
    // the GT3 body's box (glTF: x right, y up, z back)
    float glo[3] = {1e30f, 1e30f, 1e30f}, ghi[3] = {-1e30f, -1e30f, -1e30f};
    for (const Prim &p : g->body.prims)
        for (std::size_t k = 0; k < p.v.size(); k += 12)
            for (int c = 0; c < 3; ++c) glo[c] = std::min(glo[c], p.v[k + c]), ghi[c] = std::max(ghi[c], p.v[k + c]);
    // the 911's length axis (x or y) and its nose's side: where the roof (the top 15 % of the height) sits along the length,
    // against the GT3's (forward = -z): the same side of the middle on both 996 bodies
    const int len_axis = (hi[0] - lo[0]) >= (hi[1] - lo[1]) ? 0 : 1, wid_axis = 1 - len_axis;
    double roof_n = 0, roof_g = 0;
    int cn = 0, cg = 0;
    const float mid_n = (lo[len_axis] + hi[len_axis]) * 0.5f, top_n = lo[2] + (hi[2] - lo[2]) * 0.85f;
    for (const StripMesh &s : nfs.strips)
        for (const Vertex &v : s.vertices) {
            const float p[3] = {v.x, v.y, v.z};
            if (p[2] >= top_n) roof_n += p[len_axis] - mid_n, ++cn;
        }
    const float mid_g = (glo[2] + ghi[2]) * 0.5f, top_g = glo[1] + (ghi[1] - glo[1]) * 0.85f;
    for (const Prim &p : g->body.prims)
        for (std::size_t k = 0; k < p.v.size(); k += 12)
            if (p.v[k + 1] >= top_g) roof_g += -(p.v[k + 2] - mid_g), ++cg;  // along the GT3's forward (-z)
    float fwd_sign = (cn && cg && (roof_n / cn) * (roof_g / cg) < 0) ? -1.0f : 1.0f;
    if (g->nose) fwd_sign = static_cast<float>(g->nose);
    // forward f = fwd_sign on len_axis, up u = +z, left l = u x f
    float f[3] = {0, 0, 0}, u[3] = {0, 0, 1}, l[3];
    f[len_axis] = fwd_sign;
    l[0] = u[1] * f[2] - u[2] * f[1], l[1] = u[2] * f[0] - u[0] * f[2], l[2] = u[0] * f[1] - u[1] * f[0];
    // the size: the NFS model car's wheelbase over the GT3's, so the GT3's wheel arches sit on NFS's wheels (the lead's
    // run 2026-11-10: "it needs to be bigger"): the 911 Turbo's WheelInfo (CarTypeInfo +0x120) axles at +1.259 / -1.170,
    // 2.429; the GT3's tyres (glTF wheel_*_tyre) at +-1.175, 2.350: 1.034 (the wheels themselves agree: 0.319 / 0.314)
    // (car 68: the NFS model car's wheelbase, its WheelInfo front / rear x: CarTypeInfo +0x120 + 0x20 i, over GT3's)
    float scale = tuned("NFS_GT3_BODY_SCALE", g->scale);
    // (H90, the lead 2026-11-15, the roster batch: bodies on the Z8 / Vanquish / Opel came out ~5 % small, on the Diablo /
    // F50 / Mustang ~5 % big: NFS's in-game wheelbases are not the real ones) a roster import (rim_911) at its real size
    if (scale <= 0 && g->rim_911) scale = g->fit_scale;
    if (scale <= 0) {
        scale = 1;
        const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
        if (array >= 0x100000u && array < 0x8000000u && g->gt3_wheelbase > 0) {
            const std::uint32_t at = array + static_cast<std::uint32_t>(g->type) * 0x560u + 0x120u;
            const float wb = ldf(at) - ldf(at + 2u * 0x20u);
            if (wb > 1.5f && wb < 4.0f) scale = wb / g->gt3_wheelbase;
        }
    }
    // GT3 point (x right, y up, z back) -> forward -z, up y, left -x; centred along length and width, bottoms level
    const float g_mid_f = -(glo[2] + ghi[2]) * 0.5f, g_mid_l = -(glo[0] + ghi[0]) * 0.5f, g_bottom = glo[1];
    float off[3] = {0, 0, 0};
    off[len_axis] = (lo[len_axis] + hi[len_axis]) * 0.5f;
    off[wid_axis] = (lo[wid_axis] + hi[wid_axis]) * 0.5f;
    off[2] = lo[2];
    auto mesh = std::make_shared<SolidMesh>();
    mesh->solid = 0, mesh->name_hash = 0x67F7B003u;
    for (std::size_t pi = 0; pi < g->body.prims.size(); ++pi) {
        const Prim &p = g->body.prims[pi];
        StripMesh sm;
        sm.entry = static_cast<int>(pi);  // relative: the job's base is added per draw (substitute)
        for (std::size_t k = 0; k < p.v.size(); k += 12) {
            const float gf = -p.v[k + 2] - g_mid_f, gu = p.v[k + 1] - g_bottom, gl = -p.v[k] - g_mid_l;  // GT3 forward / up / left
            const float nf = -p.v[k + 5], nu = p.v[k + 4], nl = -p.v[k + 3];
            float pos[3];
            for (int c = 0; c < 3; ++c) pos[c] = off[c] + scale * (f[c] * gf + u[c] * gu + l[c] * gl);
            const float n[3] = {f[0] * nf + u[0] * nu + l[0] * nl, f[1] * nf + u[1] * nu + l[1] * nl, f[2] * nf + u[2] * nu + l[2] * nl};
            sm.vertices.push_back(vertex_of(p, k, pos, n));
        }
        sm.indices = p.idx;
        mesh->triangles += p.idx.size() / 3;
        mesh->strips.push_back(std::move(sm));
    }
    for (int k = 0; k < 3; ++k) g->fit.f[k] = f[k], g->fit.u[k] = u[k], g->fit.l[k] = l[k], g->fit.off[k] = off[k];
    g->len_axis = len_axis;
    if (hi[len_axis] > lo[len_axis]) g->shadow_k = (ghi[2] - glo[2]) * scale / (hi[len_axis] - lo[len_axis]);
    mesh->snow_key = native::car_snow::our_key(g->type);
    g->fit.scale = scale, g->fit.mid_f = g_mid_f, g->fit.mid_l = g_mid_l, g->fit.bottom = g_bottom;
    std::fprintf(stderr, "[gt3] the GT3 body fitted to the 911 Turbo's (%s): 911 box %.2f x %.2f x %.2f, GT3 %.2f x %.2f x %.2f (scale %.3f), nose %c%c\n",
                 solid_name(body_a).c_str(), hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], ghi[2] - glo[2], ghi[0] - glo[0], ghi[1] - glo[1], scale,
                 fwd_sign > 0 ? '+' : '-', len_axis == 0 ? 'x' : 'y');
    g->mesh = mesh;
    return g->mesh;
}


// (the lead 2026-11-18: "the cars all come out as donor cars instead of the new 3d models": AI racers in new cars, picked by
// GenerateRandomRideInfo or an event's pool, drew their model cars - every race rule here knew the player's car only) the
// race's cars: World::CarList (pCurrentWorld's first member, a bTList<Car>: Car +0 next, the list's head the World), each
// Car's CarTypeInfo (+0xC, its Type +0x534) and CarRenderInfo (+0x4B0, 0x930 bytes holding its eModels; its RideInfo* +4:
// SkinNumber +5). Made once a frame. The player's, AI racers', cops', traffic: every car.
struct RaceCar {
    std::uint32_t car, ri;
    std::int32_t type;
};
const std::vector<RaceCar> &race_cars() {
    static std::vector<RaceCar> cars;
    static std::uint64_t made = ~0ull;
    if (made == ps2::frame_count()) return cars;
    made = ps2::frame_count();
    cars.clear();
    if (!ps2::ld32(game::InGameFlag)) return cars;
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (!world) return cars;
    std::uint32_t node = ps2::ld32(world);
    for (int k = 0; node && node != world && k < 96; node = ps2::ld32(node), ++k) {
        const std::uint32_t info = ps2::ld32(node + 0xCu), ri = ps2::ld32(node + 0x4B0u);
        if (info) cars.push_back({node, ri, static_cast<std::int32_t>(ps2::ld32(info + 0x534u))});
    }
    return cars;
}
// the race car whose CarRenderInfo holds a model (nullptr: none)
const RaceCar *race_car_of(std::uint32_t model) {
    if (!model) return nullptr;
    for (const RaceCar &rc : race_cars())
        if (rc.ri && model >= rc.ri && model < rc.ri + 0x930u) return &rc;
    return nullptr;
}
std::uint32_t player_car() {
    const std::uint32_t player = ps2::ld32(native::players::by_index());
    return player ? ps2::ld32(player + 4) : 0;
}
std::uint32_t g_draw_ri = 0;  // the CarRenderInfo of the GT body / wheel draw being made (0: unknown)

// the player's car is car 67 and the draw is at it
bool at_player_car(const Mat &matrix) {
    if (!ps2::ld32(game::InGameFlag)) return false;
    const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
    const std::uint32_t info = car ? ps2::ld32(car + 0xCu) : 0;
    if (!info || static_cast<std::int32_t>(ps2::ld32(info + 0x534u)) != g->type) return false;
    const float dx = matrix[12] - ldf(car + 0x470u), dy = matrix[13] - ldf(car + 0x474u), dz = matrix[14] - ldf(car + 0x478u);
    return dx * dx + dy * dy + dz * dz < 9.0f;  // within 3 (a frame at top speed is ~1.5)
}

// (H79 0b) a draw of car 67: in a race the player's car (at_player_car); in the front end a 3D car (the car select's and
// its reflection, FrontEndRenderingCarList: FrontEndRenderingCar +8 RenderInfo, +0xC TheRideInfo: Type, +0x11 SkinNumber)
// whose CarRenderInfo (0x930 bytes: Body[4] +0x40, Tires +0xA0, Brakes +0x160, ...) holds the eModel drawn, of type 67.
// paint: the paint to draw (the race: the chosen one; the front end: its ride's skin)
bool car67_draw(const Mat &matrix, std::uint32_t model, int *paint, bool shared_model = false) {
    if (ps2::ld32(game::InGameFlag)) {
        // the player's car 67's own models (Car +0x4B0 pRenderInfo, a CarRenderInfo of 0x930 bytes holding its eModels, both
        // builds), not the draw's position: after a replay the car is drawn where the replay left it while its position is
        // the live one (the lead's R1 2026-11-10 15:47: the 911 Turbo in the pause menu after the replay)
        // (2026-11-18) any race car's: an AI racer's in its own ride's skin, the player's in the chosen paint
        if (model && !shared_model) {
            const RaceCar *rc = race_car_of(model);
            if (!rc || rc->type != g->type) return false;
            if (rc->car != player_car()) {
                // NFS_GT_AI=0: the other cars in their model cars' NFS bodies, as before (to compare the frame rate)
                static const bool ai = [] { const char *e = std::getenv("NFS_GT_AI"); return !(e && *e == '0'); }();
                if (!ai) return false;
                const std::uint32_t ride = ps2::ld32(rc->ri + 4u);
                *paint = ride ? native::new_cars::paint_for_skin(g->type, ps2::ld8(ride + 5u)) : -1;
                g_draw_ri = rc->ri;
                return true;
            }
            g_draw_ri = rc->ri;
        } else if (!at_player_car(matrix)) {
            return false;
        } else {
            const std::uint32_t car = player_car();
            g_draw_ri = car ? ps2::ld32(car + 0x4B0u) : 0;
        }
        *paint = native::new_cars::gt3_paint(g->type);
        return true;
    }
    const std::uint32_t head = game::FrontEndRenderingCarList;
    std::uint32_t node = ps2::ld32(head);
    for (int k = 0; node && node != head && k < 32; node = ps2::ld32(node), ++k) {
        const std::uint32_t info = ps2::ld32(node + 8u);
        if (!info || model < info || model >= info + 0x930u) continue;
        if (static_cast<std::int32_t>(ps2::ld32(node + 0xCu)) != g->type) return false;
        *paint = native::new_cars::paint_for_skin(g->type, ps2::ld8(node + 0x11u));
        return true;
    }
    return false;
}

// (H79 step 0c) the GT3's wheels in place of NFS's tyres (the lead, 2026-11-10: "the rear still sticks out: switch to the
// GT3 wheels"). The game draws car 67's tyres as the 911 Turbo's (911TURBO_TIRE_FRONT_*: its one tyre solid for all four,
// 0.294 wide, its middle 0.046 outboard of the wheel point) through each wheel's matrix (CarState::CalculateWheelMatrices:
// the wheel's spin and steering about its point at WheelInfo Position + its suspension; CarRenderInfo::Render turns the
// left ones, 0 and 3, 180 degrees about z, so a solid's -y is outboard on all four). Here, at car 67's tyre draws:
//   - the mesh is the GT3's right-hand wheel of that axle (rim and tyre, gt3_model_convert.py), centred on its tyre, in
//     the 911's axes (the body fit's), scaled so its tyre's outer diameter is the NFS tyre's (0.690: the drawn tyre
//     that meets the road; NFS_GT3_WHEEL_SCALE: another scale), so it turns and steers with NFS's wheel as its tyre did;
//   - the draw is moved (its matrix's translation, in the car body draw's frame) from NFS's wheel point to the GT3 tyre's
//     middle in the GT3 body's arch (the body fit applied to the GT3 tyre's centre), along the car's length and width;
//     the height stays NFS's (the suspension);
//   - the brake discs move with it (kept where they were against the tyre's middle), NFS's speed blur disc is not drawn.
// Physics untouched: the wheels' WheelInfo (contact, track, radius) stay the 911 Turbo's. NFS_GT3_WHEELS=0: NFS's tyres.
bool wheels_on() {
    static const bool v = [] { const char *e = std::getenv("NFS_GT3_WHEELS"); return !(e && *e == '0'); }();
    return v;
}


bool load_wheels() {
    if (g->wheels_state == 0) {
        g->wheels_state = load(g->wheels[0].body, wheel_path(g->id, true)) && load(g->wheels[1].body, wheel_path(g->id, false)) ? 1 : -1;
        // (0f) the rim's face, its spokes, is GT3's BLENDED primitive (set1_0: alpha 0 between the spokes, 253 on them,
        // i.e. a cut-out drawn through the blend unit); its "cut out" primitives are only the lip rings (radius 0.22-0.26).
        // NFS draws its own rim the same way as a cut-out (the tyre solid's square face, a rim picture with alpha). So a
        // wheel's blended primitives are drawn as cut-outs with the opaque parts (0e left them out: no spokes)
        for (Wheel &w : g->wheels)
            for (Prim &p : w.body.prims)
                if (p.mode == 2) {
                    p.mode = 1;
                    if (p.texture >= 0 && p.texture < static_cast<int>(w.body.textures.size())) {
                        auto t = std::make_shared<PreparedTexture>(*w.body.textures[static_cast<std::size_t>(p.texture)]);
                        t->alpha_test = true;
                        w.body.textures[static_cast<std::size_t>(p.texture)] = std::move(t);
                    }
                }
        if (g->wheels_state < 0) std::fprintf(stderr, "[gt3] no GT3 wheels at %s: car %d keeps NFS's tyres\n", wheel_path(g->id, true).c_str(), g->type);
    }
    return g->wheels_state > 0;
}

// (0e) the wheels' vertex colours x 2: they are GT3's plain pre-lit bytes (the rim 115 / 255, the tyre 154 / 255; not its
// "2x" packets, which gt3tool already scaled, like the body's ~250), which GT3 multiplies by its VU lighting (up to 2.0,
// GT3-revisited model.vert / model.frag); NFS's car lighting has no such gain: at x 1 the silver spokes came out as dark as
// the brake disc behind them (the lead, 2026-11-10: "the rims' spokes are missing")
constexpr float kWheelBright = 2.0f;

// (M-101 C3, 2026-11-22) the NFS tyre's size from the game's own data: its solid's bounding box (eSolid +0x40 / +0x50, the
// exporter's box: the vertices' plus 1 cm every way - 60 of 60 solids checked against their decoded vertices), not measured
// from the decoded mesh, which can be half built on its first draw (the lead's R1s 2026-11-18: "the wheels are bigger
// now", the size kept for the session); the mesh only when the solid has no box
constexpr float kSolidBoxPad = 0.01f;

bool make_wheels(const SolidMesh *nfs_tyre, std::uint32_t solid) {
    if (g->wheels[0].mesh) return true;
    if (!g->mesh || (!nfs_tyre && !solid)) return false;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    if (const guest::eSolid so{solid}; so && so.AABBMax().z() - so.AABBMin().z() > 2 * kSolidBoxPad) {
        const float a[3] = {so.AABBMin().x(), so.AABBMin().y(), so.AABBMin().z()}, b[3] = {so.AABBMax().x(), so.AABBMax().y(), so.AABBMax().z()};
        for (int k = 0; k < 3; ++k) lo[k] = a[k] + kSolidBoxPad, hi[k] = b[k] - kSolidBoxPad;
    } else if (nfs_tyre) {
        for (const StripMesh &s : nfs_tyre->strips)
            for (const Vertex &v : s.vertices) {
                const float p[3] = {v.x, v.y, v.z};
                for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]);
            }
    }
    if (lo[2] > hi[2]) return false;
    // (the lead's R1s 2026-11-18: "the wheels are bigger now" - the E 55's NFS tyre measured 0.245 for 0.326 in the car select,
    // its middle 0.165 outboard: the tyre model's mesh only partly built yet, and the size kept for the session) a whole tyre
    // is round - as long as it is tall: not yet, measured again at its next draw
    if (std::fabs((hi[0] - lo[0]) - (hi[2] - lo[2])) > 0.05f * std::max(hi[0] - lo[0], hi[2] - lo[2])) {
        if (static int told = 0; told++ < 4)
            std::fprintf(stderr, "[gt3] car %d: its NFS tyre not whole yet (%.3f long, %.3f tall): the wheels wait\n", g->type, hi[0] - lo[0], hi[2] - lo[2]);
        return false;
    }
    const float nfs_radius = (hi[2] - lo[2]) * 0.5f;  // (its rim face is a square of the tyre's size: the box is the tyre's)
    g->nfs_out = -(lo[1] + hi[1]) * 0.5f;
    float box[2][2][3];
    for (int w = 0; w < 2; ++w) {
        float *glo = box[w][0], *ghi = box[w][1];
        for (int k = 0; k < 3; ++k) glo[k] = 1e30f, ghi[k] = -1e30f;
        for (const Prim &p : g->wheels[w].body.prims)
            for (std::size_t k = 0; k < p.v.size(); k += 12)
                for (int c = 0; c < 3; ++c) glo[c] = std::min(glo[c], p.v[k + c]), ghi[c] = std::max(ghi[c], p.v[k + c]);
        g->wheels[w].radius = (ghi[1] - glo[1]) * 0.5f;
    }
    if (g->wheels[0].radius <= 0) return false;
    if (g->rim_911)
        for (int w = 0; w < 2; ++w) g->axle_size[w] = g->wheels[w].radius * g->fit.scale / nfs_radius * g->fit_tyre;
    // (0d, the lead after 0c: "the wheels about 7 % smaller", "the axles about 7 % closer together") NFS_GT3_WHEEL_SIZE
    // (default 0.93) x the diameter match, NFS_GT3_WHEELBASE (default 1: 0e, the GT3 body's own arches, measured from its
    // lower edge, are centred at +1.15 / -1.17, where its tyres are; 0.93 left the rear 8.5 cm ahead of its arch) x the
    // distance between the axles (each toward
    // their middle); NFS_GT3_WHEEL_SCALE: an absolute scale instead of the first
    const auto env = [](const char *name, float dflt) { const char *e = std::getenv(name); return e ? static_cast<float>(std::atof(e)) : dflt; };
    if (!(g->wheel_scale > 0)) {
        g->wheel_scale = g->env && std::getenv("NFS_GT3_WHEEL_SCALE") ? env("NFS_GT3_WHEEL_SCALE", 1.0f) : nfs_radius / g->wheels[0].radius * tuned("NFS_GT3_WHEEL_SIZE", g->wheel_size);
        g->wheelbase = tuned("NFS_GT3_WHEELBASE", 1.0f);
    }
    const float scale = g->wheel_scale, wheelbase = g->wheelbase;
    for (int w = 0; w < 2; ++w) {
        Wheel &wh = g->wheels[w];
        const float c[3] = {(box[w][0][0] + box[w][1][0]) * 0.5f, (box[w][0][1] + box[w][1][1]) * 0.5f, (box[w][0][2] + box[w][1][2]) * 0.5f};
        g->fit.point(c, wh.centre);
        wh.drop = std::max(0.0f, nfs_radius - wh.radius * scale);
        auto mesh = std::make_shared<SolidMesh>();
        mesh->solid = 0, mesh->name_hash = 0x67F7B010u + static_cast<std::uint32_t>(w);
        for (std::size_t pi = 0; pi < wh.body.prims.size(); ++pi) {
            const Prim &p = wh.body.prims[pi];
            StripMesh sm;
            sm.entry = static_cast<int>(pi);
            for (std::size_t k = 0; k < p.v.size(); k += 12) {
                const float d[3] = {p.v[k] - c[0], p.v[k + 1] - c[1], p.v[k + 2] - c[2]};
                float pos[3], n[3];
                g->fit.dir(d, pos, scale), g->fit.dir(&p.v[k + 3], n, 1.0f);
                sm.vertices.push_back(vertex_of(p, k, pos, n, p.mode == 0 ? 1.0f : kWheelBright));  // (the tyre: x 1, unlit: the rubber's own dark)
            }
            sm.indices = p.idx;
            mesh->triangles += p.idx.size() / 3;
            mesh->strips.push_back(std::move(sm));
        }
        wh.mesh = mesh;
    }
    const float mid = (g->wheels[0].centre[0] + g->wheels[1].centre[0]) * 0.5f;
    for (Wheel &wh : g->wheels) wh.centre[0] = mid + (wh.centre[0] - mid) * wheelbase;
    // (0f, the lead after 0e: "the front tyres back about 50 % more than you moved them forward (0e: 8.5 cm), the rear
    // forward a bit") NFS_GT3_FRONT_SHIFT (default -0.128 m: 1.5 x 8.5 cm back) / NFS_GT3_REAR_SHIFT (default +0.04 m),
    // along the car (+ forward)
    // (0g: the lead's R1 13-16-37: the front now too far back: "50 % of what you moved them forward", 0.043)
    g->wheels[0].centre[0] += tuned("NFS_GT3_FRONT_SHIFT", g->front_shift), g->wheels[1].centre[0] += tuned("NFS_GT3_REAR_SHIFT", g->rear_shift);
    const float arch_x[2] = {g->wheels[0].centre[0], g->wheels[1].centre[0]};  // (H90) the GT3 arches along the car, before the fit page's shift
    g->wheels[0].centre[0] += g->fit_shift[0], g->wheels[1].centre[0] += g->fit_shift[1];
    // (0f, "lower to the ground") the body was set on the 911 body's bottom; GT3's lowest points (the arch liners) reach
    // its ground, the 911's sit 17 cm above NFS's road. Now the body is lowered so its arches sit on the drawn wheels as in
    // GT3: the GT3 tyre centre in the fitted body (front) against the drawn wheel's centre at rest (WheelInfo z of car 67,
    // + the suspension at rest, 0.05 in the lead's reports, - the wheel's drop). NFS_GT3_BODY_LOWER=<m>: another amount
    {
        const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
        float wheel_z = 0.11f;
        if (array >= 0x100000u && array < 0x8000000u) {
            const std::uint32_t w = ps2::ld32(array + static_cast<std::uint32_t>(g->type) * 0x560u + 0x128u);
            float z;
            std::memcpy(&z, &w, 4);
            if (z > -1.0f && z < 1.0f) wheel_z = z;
        }
        // (0g, the lead: "too low, 87 % of it")
        // (the lead's own setting, 2026-11-10: NFS_GT3_BODY_LOWER=0.105, NFS_GT3_FRONT_SHIFT=-0.030: the defaults now;
        // NFS_GT3_BODY_LOWER=auto: the measured 87 % above)
        const char *e = g->env ? std::getenv("NFS_GT3_BODY_LOWER") : nullptr;
        const float measured = 0.87f * std::max(0.0f, g->wheels[0].centre[2] - (wheel_z + 0.05f - g->wheels[0].drop));
        g->body_lower = (e && std::string(e) == "auto") || (!e && g->lower < 0) ? measured : tuned("NFS_GT3_BODY_LOWER", g->lower);
        if (g->rim_911) {
            // (H90, the lead 2026-11-15: "compare the wheel well to tyre clearance from the vanilla HP2 models") the body set
            // so its arch clearance is its NFS model car's own: on both bodies the same measure, the lowest body point over
            // the wheel (within 5 cm of the axle along the car, outboard of the tyre's middle, above the axle) less the
            // drawn tyre's top at rest (the physics wheel z + 0.05, as the drawn wheel sits). Front and rear averaged
            const SolidMesh nfs_body = *donor_at_rest(g->body_a);
            const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
            float sum = 0, per[2] = {0, 0};
            int n = 0;
            for (int a = 0; a < 2; ++a) {
                const std::uint32_t wi = array + static_cast<std::uint32_t>(g->type) * 0x560u + 0x120u + (a == 0 ? 0u : 2u) * 0x20u;
                const float px = ldf(wi), py = std::fabs(ldf(wi + 4u)) + g->nfs_out, pz = ldf(wi + 8u) + 0.05f;
                if (g->nose > 0) {
                    // (H108, the lead's R1 2026-11-17: the 190 E's rake wrong) a GT4 body (nose +1) is modelled standing on its own
                    // real-size tyres, which the stand-in wheels are: each axle's tyre centre on the drawn tyre's centre (the physics
                    // wheel at rest + its lift onto the road), not the NFS car's arch gap (the 190 E's flared rear arches dropped its
                    // rear 13 cm against 2 cm at the front)
                    const float up = tyre_up(nfs_radius * g->axle_size[a], a);
                    const float lower = g->wheels[a].centre[2] - (pz + up);
                    std::fprintf(stderr, "[gt3] car %d's %s axle (GT4): its tyre centre %.3f on the drawn one %.3f: lowered %.3f\n", g->type,
                                 a == 0 ? "front" : "rear", g->wheels[a].centre[2], pz + up, lower);
                    sum += lower, ++n, per[a] = lower;
                    continue;
                }
                float lip_n = 1e30f, lip_g = 1e30f;
                for (const StripMesh &sm : nfs_body.strips)
                    for (const Vertex &v : sm.vertices)
                        if (std::fabs(v.x - px) < 0.05f && std::fabs(v.y) >= py && v.z > pz) lip_n = std::min(lip_n, v.z);
                for (const StripMesh &sm : g->mesh->strips)
                    for (const Vertex &v : sm.vertices)
                        if (std::fabs(v.x - arch_x[a]) < 0.05f && std::fabs(v.y) >= py && v.z > g->wheels[a].centre[2]) lip_g = std::min(lip_g, v.z);
                if (lip_n > 1e29f || lip_g > 1e29f) continue;
                const float gap = lip_n - pz - nfs_radius;  // the NFS car's own (its tyre's radius)
                const float up = tyre_up(nfs_radius * g->axle_size[a], a), drawn_r = nfs_radius * g->axle_size[a];
                const float lower = lip_g - (pz + up) - drawn_r - gap;
                std::fprintf(stderr, "[gt3] car %d's %s arch: its NFS model car's clearance %.3f (lip %.3f over the wheel at rest %.3f), the GT3 lip %.3f: lowered %.3f\n",
                             g->type, a == 0 ? "front" : "rear", gap, lip_n, pz, lip_g, lower);
                sum += lower, ++n, per[a] = lower;
            }
            if (n) g->body_lower = sum / static_cast<float>(n);
            g->body_lower -= g->fit_height;
            // (H90, the lead: "some cars have lots of rake") the donors' wheels are not level (the Diablo's rear 3 cm above its
            // front, the F50 / 360's 1.5 cm, the Mustang's front 2.5 cm): the averaged lowering left one end's clearance off.
            // Each axle's own: the body turned about the axles' middle so both match (+ nose down), the page's rake on top
            const float span = arch_x[0] - arch_x[1];
            g->pitch_x = 0.5f * (arch_x[0] + arch_x[1]);
            g->body_pitch = (n == 2 && span > 0.5f ? native::exact::atan((per[0] - per[1]) / span) : 0.0f) + g->fit_pitch * 3.14159265f / 180.0f;
            std::fprintf(stderr, "[gt3] car %d's rake %.2f degrees (+ nose down; the page's %.2f)\n", g->type, g->body_pitch * 180.0f / 3.14159265f, g->fit_pitch);
        } else if (g->arch_gap >= 0) {
            // (H90) the arch lip over each GT3 tyre: the lowest body vertex outboard of the tyre's outer face (within 3 cm),
            // over its middle (within 0.3 of its radius along the car), above 0.3 of its radius; GT3 units, from the tyre centre
            float lip[2] = {0, 0};
            for (int w = 0; w < 2; ++w) {
                const float cy = (box[w][0][1] + box[w][1][1]) * 0.5f, cz = (box[w][0][2] + box[w][1][2]) * 0.5f, r = g->wheels[w].radius;
                const float out = std::max(std::fabs(box[w][0][0]), std::fabs(box[w][1][0]));
                float best = 1e30f;
                for (const Prim &p : g->body.prims)
                    for (std::size_t k = 0; k < p.v.size(); k += 12)
                        if (std::fabs(p.v[k]) > out - 0.03f && std::fabs(p.v[k + 2] - cz) < 0.3f * r && p.v[k + 1] > cy + 0.3f * r) best = std::min(best, p.v[k + 1] - cy);
                lip[w] = best < 1e29f ? best : r;
            }
            // tyre centres together (the measured lowering at 100 %), then up until the lip is arch_gap over NFS's tyre top
            const float full = std::max(0.0f, g->wheels[0].centre[2] - (wheel_z + 0.05f - g->wheels[0].drop));
            const float lip_fit = 0.5f * (lip[0] + lip[1]) * g->fit.scale;
            // (the drawn tyre's radius: NFS's, or for rim_911 cars its GT3 size)
            const float drawn_r = g->rim_911 ? nfs_radius * 0.5f * (g->axle_size[0] + g->axle_size[1]) : nfs_radius;
            g->body_lower = full - (drawn_r + g->arch_gap - lip_fit);
            // (H90) the drawn tyres raised onto the road (tyre_up): the body with them, the gap kept
            const float up = g->rim_911 ? tyre_up(nfs_radius * g->axle_size[0], 0) : 0.0f;
            g->body_lower -= up;
            std::fprintf(stderr, "[gt3] car %d's tyres drawn %.3f higher (on the road), the body with them\n", g->type, up);
            std::fprintf(stderr, "[gt3] car %d's arch lips %.3f / %.3f over its GT3 tyre centres (x %.3f = %.3f): the body lowered %.3f for a %.3f gap over NFS's tyre (radius %.3f)\n",
                         g->type, lip[0], lip[1], g->fit.scale, lip_fit, g->body_lower, g->arch_gap, nfs_radius);
        }
        g->body_lower -= g->raise;  // (0.105, the lead's; then 1 cm higher with the tyres: more room)
    }
    std::fprintf(stderr, "[gt3] the GT3 body lowered %.3f (its arches on the wheels)\n", g->body_lower);
    std::fprintf(stderr, "[gt3] the GT3 wheels: scale %.3f (NFS tyre radius %.3f / GT3 %.3f, rear %.3f; body %.3f), at front (%.3f, +-%.3f, %.3f lower), "
                 "rear (%.3f, +-%.3f, %.3f lower) (axles x %.3f; NFS's tyre middle %.3f outboard of its wheel point)\n", scale, nfs_radius, g->wheels[0].radius,
                 g->wheels[1].radius, g->fit.scale, g->wheels[0].centre[0], -g->wheels[0].centre[1], g->wheels[0].drop, g->wheels[1].centre[0], -g->wheels[1].centre[1],
                 g->wheels[1].drop, wheelbase, g->nfs_out);
    return true;
}

// the job's mesh becomes `mesh` (its strips name entries from 0) and its strips GT3 primitives, each with its texture: opaque
// and cut out ones in the job's biggest drawn opaque strip's group / flags / material, blended ones in a blended group's
// (none: with the opaque one for the body, not drawn for a wheel; a wheel's opaque parts, its tyre, get no env pass). The job's own strips get no texture (not drawn).
float brightness(const TextureRef &tex);  // below

// (M-100, the lead 2026-11-17: "none of the cars have headlights and taillights") the lamp state NFS itself worked out for the
// car whose body this eModel is (CarRenderInfo::UpdateLightStateTextures, every frame): its lamp slots
// DamageableSkinReplacementTextureTable[8 head left, 9 head right, 10 brake left, 11 brake right] (+0x560, 0x1C each:
// OldNameHash, NewNameHash) point at the "on" texture (UsedTextureInfos +0x2B0: ReplaceHeadlightHash[1] +0x80,
// ReplaceBrakelightHash[1] +0x8C) when lit. The CarRenderInfo is found from the eModel (Body[k] at +0x40 + 0x18 k) and checked
// by its slot table naming its own lamp slots (MappedLightHash +0x50). Bit 0 head lamps lit, bit 1 brake lamps lit; -1 unknown
int lamp_state(std::uint32_t model) {
    for (std::uint32_t k = 0; k < 4; ++k) {
        if (model < 0x40u + 0x18u * k) break;
        const std::uint32_t ri = model - 0x40u - 0x18u * k, used = ri + 0x2B0u, table = ri + 0x560u;
        const std::uint32_t mapped_brake = ps2::ld32(used + 0x50u + 8u), mapped_head = ps2::ld32(used + 0x50u);
        if (!mapped_brake || ps2::ld32(table + 10u * 0x1Cu) != mapped_brake || ps2::ld32(table + 8u * 0x1Cu) != mapped_head) continue;
        if (static int dumped = 0; std::getenv("NFS_GT_LAMP_LOG") && dumped++ < 3) {  // (debugging: NFS_GT_LAMP_LOG=1)
            std::fprintf(stderr, "[gt3] lamp slots of %08X:", ri);
            for (std::uint32_t t = 8; t < 12; ++t) std::fprintf(stderr, " [%u] old %08X new %08X", t, ps2::ld32(table + t * 0x1Cu), ps2::ld32(table + t * 0x1Cu + 4u));
            std::fprintf(stderr, " | head %08X %08X %08X brake %08X %08X %08X mapped %08X %08X %08X %08X\n", ps2::ld32(used + 0x7Cu), ps2::ld32(used + 0x80u), ps2::ld32(used + 0x84u),
                         ps2::ld32(used + 0x88u), ps2::ld32(used + 0x8Cu), ps2::ld32(used + 0x90u), ps2::ld32(used + 0x50u), ps2::ld32(used + 0x54u), ps2::ld32(used + 0x58u), ps2::ld32(used + 0x5Cu));
        }
        const bool head = ps2::ld32(table + 8u * 0x1Cu + 4u) == ps2::ld32(used + 0x80u);
        const bool brake = ps2::ld32(table + 10u * 0x1Cu + 4u) == ps2::ld32(used + 0x8Cu);
        return (head ? 1 : 0) | (brake ? 2 : 0);
    }
    return -1;
}
int g_lamps = -1;  // the body being put in: its lamp_state
bool g_tail_lit = false;  // (car_render) the car drawn: its tail lights on by themselves now (the hour, or his file)
bool g_dark_head = false, g_dark_tail = false;  // (car_render) the car drawn: its head / tail lights off at this time of day by the lead's file
// (H160) which of the car's lamps are broken, by the same slots ([2] of each Replace...Hash: the _DAMAGED texture): bit 0 head left, 1 head right, 2 brake
// left, 3 brake right; and whether each is lit (bits 4 .. 7). For bodies with lamps of their own a side (gt_branch 16 / 32: the Ford GT90)
int broken_lamps(std::uint32_t model) {
    for (std::uint32_t k = 0; k < 4; ++k) {
        if (model < 0x40u + 0x18u * k) break;
        const std::uint32_t ri = model - 0x40u - 0x18u * k, used = ri + 0x2B0u, table = ri + 0x560u;
        const std::uint32_t mapped_brake = ps2::ld32(used + 0x50u + 8u), mapped_head = ps2::ld32(used + 0x50u);
        if (!mapped_brake || ps2::ld32(table + 10u * 0x1Cu) != mapped_brake || ps2::ld32(table + 8u * 0x1Cu) != mapped_head) continue;
        int bits = 0;
        for (std::uint32_t i = 0; i < 4; ++i) {
            const std::uint32_t now = ps2::ld32(table + (8u + i) * 0x1Cu + 4u), hashes = used + (i < 2 ? 0x7Cu : 0x88u);
            if (now == ps2::ld32(hashes + 8u)) bits |= 1 << i;
            else if (now == ps2::ld32(hashes + 4u)) bits |= 16 << i;
        }
        return bits;
    }
    return 0;
}
int g_broken = 0;  // the body being put in: its broken_lamps

// (H160) the damage (read_dents) on the car: its 32 zones' amounts are the game's (Car::pCarDamage +0x848, BodyDamage +8, CompressedAppliedDamageAmounts +0x2A,
// 128 = 1), read only. A vertex stands at rest + dent x its zone's amount; the triangles scuffed past half damage get the game's SKRATCHES over the paint
constexpr int kDamageSteps = 15;  // an amount in 15 steps: a mesh each (a hit makes a new one)
std::array<std::uint8_t, 32> g_hits{};
bool g_hit = false;
TextureRef g_scratches;
// the car being put in: its zones' amounts (g_hits, g_hit: any)
void read_damage() {
    g_hit = false;
    if (!g_draw_ri || !ps2::ld32(game::InGameFlag) || !g || !g->body.damage) return;
    for (const RaceCar &rc : race_cars()) {
        if (rc.ri != g_draw_ri) continue;
        const std::uint32_t damage = ps2::ld32(rc.car + (game::kRelease ? 0x848u : 0x844u));
        if (!damage) return;
        for (std::uint32_t k = 0; k < 32; ++k) {
            g_hits[k] = static_cast<std::uint8_t>(std::min(kDamageSteps, (ps2::ld8(damage + 0x32u + k) * kDamageSteps + 64) / 128));
            g_hit = g_hit || g_hits[k];
        }
        return;
    }
}
// the mesh's vertices (one for one the prims') moved to the dents; the scuffed triangles as a strip of their own (entry -1: none)
void dent(SolidMesh &m, const std::vector<Prim> &prims, int scuff_entry) {
    StripMesh scuffs;
    scuffs.entry = scuff_entry;
    for (std::size_t k = 0; k < prims.size() && k < m.strips.size(); ++k) {
        StripMesh &st = m.strips[k];
        const std::vector<std::uint32_t> &dents = prims[k].dents;
        const std::vector<std::uint8_t> &weights = prims[k].scuff;
        const std::size_t n = prims[k].v.size() / 12;
        if (st.vertices.size() != n || dents.size() != n) continue;
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint32_t key = dents[i];
            const float amount = static_cast<float>(g_hits[key >> 3 & 31u]) / static_cast<float>(kDamageSteps) * 0.02f * g->fit.scale;
            if (amount <= 0.0f || !(key >> 14)) continue;
            const auto s6 = [&](int shift) { return static_cast<float>((static_cast<int>(key >> shift & 63u) ^ 32) - 32) * amount; };
            const float x = s6(14) * g->body.dent_xz, y = s6(20) * g->body.dent_y, z = s6(26) * g->body.dent_xz;  // (the file's: right, up, back)
            Vertex &v = st.vertices[i];
            v.x += -z * g->fit.f[0] + y * g->fit.u[0] - x * g->fit.l[0];
            v.y += -z * g->fit.f[1] + y * g->fit.u[1] - x * g->fit.l[1];
            v.z += -z * g->fit.f[2] + y * g->fit.u[2] - x * g->fit.l[2];
        }
        if (scuff_entry >= 0 && weights.size() == n && prims[k].gt_pass == 0 && !prims[k].gt_branch && scuffs.vertices.size() < 60000)
            for (std::size_t i = 0; i + 2 < st.indices.size(); i += 3) {
                const std::size_t a = st.indices[i], b = st.indices[i + 1], c = st.indices[i + 2];
                int weight = 0;
                bool past = true;
                for (std::size_t q : {a, b, c}) weight += weights[q], past = past && g_hits[dents[q] >> 3 & 31u] * 2 > kDamageSteps;
                if (!past || weight < 345) continue;  // (0.45 of full at the mean)
                const Vertex &va = st.vertices[a], &vb = st.vertices[b], &vc = st.vertices[c];
                const float nx = std::fabs(static_cast<float>(va.nx + vb.nx + vc.nx)), ny = std::fabs(static_cast<float>(va.ny + vb.ny + vc.ny)), nz = std::fabs(static_cast<float>(va.nz + vb.nz + vc.nz));
                for (std::size_t q : {a, b, c}) {
                    Vertex v = st.vertices[q];
                    // laid by the surface's main axis: a metre along the car (or across its ends) a repeat, the texture 4 : 1
                    v.s = nx > ny && nx > nz ? v.y : v.x, v.t = (nz > nx && nz > ny ? v.y : v.z) * 4.0f;
                    scuffs.indices.push_back(static_cast<std::uint16_t>(scuffs.vertices.size()));
                    scuffs.vertices.push_back(v);
                }
            }
    }
    if (scuff_entry >= 0) {
        if (scuffs.vertices.empty()) scuffs.vertices.resize(3), scuffs.indices = {0, 1, 2};  // (no triangle past half yet: one of no size)
        m.triangles += scuffs.indices.size() / 3;
        m.strips.push_back(std::move(scuffs));
    }
}
// the lights on by default: CurrentTrackInfo's +0x44 (s16) 2 or 3 (evening, night: CarRenderInfo::UpdateLightStateTextures's own
// test), or the front end (its cars with their lamps on: car_select_lamps)
bool lights_by_default() {
    if (!ps2::ld32(game::InGameFlag)) return true;
    const std::uint32_t track = ps2::ld32(game::CurrentTrackInfo);
    return track && static_cast<std::uint32_t>(static_cast<std::int16_t>(ps2::ld16(track + 0x44u)) - 2) < 3u;  // (2 evening, 3 night, 4 dawn: the release's own test, 0x120148)
}

// (the lead 2026-11-18: "The popups need an animation, they comedically just teleport up and down ... 0.65 seconds to come
// up, stay up for 7 seconds. While the animation is playing we do not use the HP2 light source effect, it comes on only after
// the popup is completely ON. Also the popups will be in the up position whenever the game switches on the lights by default")
// GT4 has the pods two ways, closed lids by day (callback 7 branch 0) and raised pods by night (branch 1): here a pop-up car's
// raised pods are turned about a hinge between the two. Per car body (its fitted mesh: x forward, y left, z up), per side:
// the pods = its night-branch parts in the front half, high on the car; the lids = its day-branch parts there; the hinge and
// the closing turn (about the car's left axis) found by search - three hinge points (the pod's rear-bottom, rear-top,
// front-bottom corner), both ways, 0 .. 150 degrees - as the pose whose top and middle best match the closed lids'.
// Per car on the road (its CarRenderInfo): rises over 0.65 s when NFS turns its headlights on, stays up while they are on and
// 7 s after they go off (a flash with the horn button), then folds down over 0.65 s; a car first seen with its lights on
// (lights on by default: evening races, the car select) starts up. The head lamp flares only once the pods are fully up.
// NFS_GT_POPUP=0: off (the teleport).
constexpr std::int32_t kPopupCars[] = {116, 120, 123, 138, 102, 99};  // Cizeta V16T, Corvette ZR-1, RX-7 Spirit R, RX-7 Bathurst R (gt4_roster.tsv popup), NSX Type S Zero, Esprit Sport 350
// (the lead 2026-12-17: "the espirit doesnt work, nsx type s doesnt work") two whose parts the height rule sorts wrongly, by the part's number in the body file (gt_viewer's
// POPUP_PARTS the same): pods (bits) turn, wells (the dark opening under a raised lamp) stay put, lids only while down; floor (the file's metres up): what of a part lies
// lower (a bumper lamp's share of a reflection layer) stays too. The Esprit has no closed lid of its own: its lamp is laid on the opening
struct PopupParts {
    std::int32_t type;
    std::uint64_t pods, wells, lids;
    float floor;
};
constexpr std::uint64_t bits(std::initializer_list<int> l) { std::uint64_t v = 0; for (const int k : l) v |= 1ull << k; return v; }
constexpr PopupParts kPopupParts[] = {{102, bits({8, 9, 10, 11, 12}), bits({55, 56}), bits({49, 50}), 0.42f}, {99, bits({57, 59, 60, 61, 62, 63}), bits({56}), 0, 0.44f}};
constexpr int kEspritLastPod = 64;  // (the 65th part)
constexpr float kPopupRise = 0.65f, kPopupHold = 7.0f;
constexpr int kPopupSteps = 24;  // poses a rise is drawn in (each its own mesh, cached)
struct PopupSide {
    bool ok = false;
    float hx = 0, hz = 0, angle = 0;  // the hinge (x, z) and the closing turn (radians, about +y)
};
struct PopupGeo {
    const SolidMesh *mesh = nullptr;
    std::vector<std::int8_t> kind;  // per part: 0 other, 1 pod (its vertices' side: y), 3 lid
    std::vector<std::int8_t> panel;  // per pod part: its raised top panel (the lid's texture: the same panel lifted) - kept whole
    // (the lead 2026-11-18: the Cizeta "has two sets of lamps each side so they need to open individually", "4 different lights
    // popping up like the RX7") per pod: [0] right, [1] right rear, [2] left, [3] left rear - the rear lamp behind `fsplit` along
    // the car (the Cizeta's lamps sit one behind the other on each side's strip: split at the middle of its lids' length), each
    // TRIANGLE by its middle (the two lamps meet on one line); else one pod a side ([0], [2])
    PopupSide side[4];
    float fsplit = -1e9f;
    bool by_triangle() const { return fsplit > -1e8f; }
    // (the lead's screenshots 22:28: "the behind light's texture is stuck to the front lights ass") the rear lamp's face - its
    // glass and layers - stands up to 1.6 cm ahead of the lids' line (f 1.868 .. 1.886): the housings split 2 cm further
    // forward than the lids (which keep the opening's line: the front lamps' pivot)
    static constexpr float kPodAhead = 0.02f;
    float split_for(bool pod) const { return fsplit + (pod ? kPodAhead : 0.0f); }
    int group(float y, float f, bool pod = true) const { return (y >= 0 ? 2 : 0) + (by_triangle() && f < split_for(pod) ? 1 : 0); }
    int group(const Vertex &v) const { return group(v.y, v.x); }
    int group(const Vertex &a, const Vertex &b, const Vertex &c, bool pod = true) const { return group((a.y + b.y + c.y) / 3.0f, (a.x + b.x + c.x) / 3.0f, pod); }
    // a strip's triangles as a vertex list, three a triangle; by triangle: each cut at fsplit (the Cizeta's side pods run the
    // length of both lamps: their pieces on either side of the line, each a lamp's)
    void cut(const StripMesh &st, std::vector<Vertex> &out, bool pod = true, bool whole = false) const {
        const float fsplit = split_for(pod);
        const auto lerp = [](const Vertex &a, const Vertex &b, float t) {
            Vertex v = a;
            v.x = a.x + (b.x - a.x) * t, v.y = a.y + (b.y - a.y) * t, v.z = a.z + (b.z - a.z) * t;
            v.s = a.s + (b.s - a.s) * t, v.t = a.t + (b.t - a.t) * t, v.q = a.q + (b.q - a.q) * t;
            v.nx = static_cast<std::int8_t>(a.nx + (b.nx - a.nx) * t), v.ny = static_cast<std::int8_t>(a.ny + (b.ny - a.ny) * t), v.nz = static_cast<std::int8_t>(a.nz + (b.nz - a.nz) * t);
            v.r = static_cast<std::uint8_t>(a.r + (b.r - a.r) * t), v.g = static_cast<std::uint8_t>(a.g + (b.g - a.g) * t);
            v.b = static_cast<std::uint8_t>(a.b + (b.b - a.b) * t), v.a = static_cast<std::uint8_t>(a.a + (b.a - a.a) * t);
            return v;
        };
        for (std::size_t t = 0; t + 2 < st.indices.size(); t += 3) {
            const Vertex tri[3] = {st.vertices[st.indices[t]], st.vertices[st.indices[t + 1]], st.vertices[st.indices[t + 2]]};
            if (!by_triangle() || whole) {
                out.insert(out.end(), tri, tri + 3);
                continue;
            }
            for (int side = 0; side < 2; ++side) {
                const auto keep = [&](const Vertex &v) { return side == 0 ? v.x >= fsplit : v.x < fsplit; };
                Vertex poly[4];
                int n = 0;
                for (int e = 0; e < 3; ++e) {
                    const Vertex &a = tri[e], &b = tri[(e + 1) % 3];
                    if (keep(a)) poly[n++] = a;
                    if (keep(a) != keep(b) && n < 4) poly[n++] = lerp(a, b, (fsplit - a.x) / (b.x - a.x));
                }
                for (int q = 1; q + 1 < n; ++q) out.push_back(poly[0]), out.push_back(poly[q]), out.push_back(poly[q + 1]);
            }
        }
    }
    float floor = -1e9f;     // (PopupParts) in the mesh's frame: vertices of triangles reaching below do not turn
    bool lid_turns = false;  // the lid turns with the pod (the ZR-1's barrels); else the lids only while down
};
bool popup_car(std::int32_t type) {
    static const bool on = [] { const char *e = std::getenv("NFS_GT_POPUP"); return !(e && *e == '0'); }();
    return on && std::find(std::begin(kPopupCars), std::end(kPopupCars), type) != std::end(kPopupCars);
}
void turn(float hx, float hz, float a, float &x, float &z) {
    const float c = native::exact::cos(a), sn = native::exact::sin(a), dx = x - hx, dz = z - hz;
    x = hx + dx * c - dz * sn, z = hz + dx * sn + dz * c;
}
const PopupGeo &popup_geo(const SolidMesh &mesh, const std::vector<Prim> &prims) {
    // (by the mesh's ObjectId, not its address: object_id.hpp - a GT car's mesh freed and another made at its address, at once
    // on the console's allocator, got the old one's lamps: the car select's return visit, 2026-12-15)
    static std::map<std::uint64_t, PopupGeo> cache;
    if (cache.size() > 256) cache.clear();  // (dead meshes' entries: a few cars' worth kept)
    PopupGeo &pg = cache[mesh.oid.id];
    if (pg.mesh == &mesh) return pg;
    pg = PopupGeo{};
    pg.mesh = &mesh;
    pg.kind.assign(prims.size(), 0);
    float zlo = 1e9f, zhi = -1e9f;
    for (const StripMesh &st : mesh.strips)
        for (const Vertex &v : st.vertices) zlo = std::min(zlo, v.z), zhi = std::max(zhi, v.z);
    // (a part reaching the car's upper half, in its front half: both pods are often one part - the side is per vertex; the
    // bumper's lamps stay below)
    const float high = zlo + 0.5f * (zhi - zlo);
    for (std::size_t pi = 0; pi < prims.size() && pi < mesh.strips.size(); ++pi) {
        const auto &vs = mesh.strips[pi].vertices;
        if (vs.empty() || prims[pi].gt_pass < 0) continue;
        float mx = 0, top = -1e9f;
        for (const Vertex &v : vs) mx += v.x, top = std::max(top, v.z);
        if (mx <= 0 || top < high) continue;
        const int br = prims[pi].gt_branch & 3;
        pg.kind[pi] = br == 2 ? 1 : br == 1 ? 3 : 0;
    }
    if (const auto *pp = std::find_if(std::begin(kPopupParts), std::end(kPopupParts), [](const PopupParts &p) { return p.type == g->type; }); pp != std::end(kPopupParts)) {
        float lo = 1e9f, hi = -1e9f;  // (the file's heights -> the mesh's)
        for (std::size_t pi = 0; pi < prims.size(); ++pi) {
            for (std::size_t k = 1; k < prims[pi].v.size(); k += 12) lo = std::min(lo, prims[pi].v[k]), hi = std::max(hi, prims[pi].v[k]);
            const bool in = pi < 64, last = pp->type == 99 && pi == static_cast<std::size_t>(kEspritLastPod);
            pg.kind[pi] = last || (in && (pp->pods >> pi & 1)) ? 1 : in && (pp->wells >> pi & 1) ? 2 : in && (pp->lids >> pi & 1) ? 3 : 0;
        }
        if (hi > lo) pg.floor = zlo + (pp->floor - lo) / (hi - lo) * (zhi - zlo);
        // per side: hinged on the lid's back edge, turned down by the degree until nothing of the lamp stands 1.2 cm over the lid's (the opening's) plane
        const int lid_kind = pp->lids ? 3 : 2;
        for (int sd = 0; sd < 2; ++sd) {
            std::vector<std::pair<float, float>> pod, lid;  // (forward, up)
            for (std::size_t pi = 0; pi < pg.kind.size() && pi < mesh.strips.size(); ++pi) {
                if (pg.kind[pi] != 1 && pg.kind[pi] != lid_kind) continue;
                const StripMesh &st = mesh.strips[pi];
                for (std::size_t t = 0; t + 2 < st.indices.size(); t += 3) {
                    const Vertex &a = st.vertices[st.indices[t]], &b = st.vertices[st.indices[t + 1]], &c = st.vertices[st.indices[t + 2]];
                    if (std::min({a.z, b.z, c.z}) < pg.floor || (a.y + b.y + c.y >= 0) != (sd == 1)) continue;
                    for (const Vertex *v : {&a, &b, &c}) (pg.kind[pi] == 1 ? pod : lid).push_back({v->x, v->z});
                }
            }
            if (pod.empty() || lid.empty()) continue;
            float mf = 0, mu = 0, back = 1e9f, sff = 0, sfu = 0;
            for (const auto &[f, u] : lid) mf += f, mu += u, back = std::min(back, f);
            mf /= static_cast<float>(lid.size()), mu /= static_cast<float>(lid.size());
            for (const auto &[f, u] : lid) sff += (f - mf) * (f - mf), sfu += (f - mf) * (u - mu);
            const float slope = sff > 1e-9f ? sfu / sff : 0.0f, hu = mu + slope * (back - mf);
            float best = 1e9f;
            int closed = 0;
            for (int deg = -5; deg >= -70; --deg) {
                const float ang = static_cast<float>(deg) * 3.14159265f / 180.0f;
                float over = 0;
                for (const auto &[f0, u0] : pod) {
                    float f = f0, u = u0;
                    turn(back, hu, ang, f, u);
                    over += std::max(0.0f, u - (mu + slope * (f - mf)) - 0.012f);
                }
                const float score = over / static_cast<float>(pod.size()) - 0.0001f * static_cast<float>(deg);
                if (score < best) best = score, closed = deg, pg.side[sd * 2] = {true, back, hu, ang};
            }
            std::fprintf(stderr, "[gt3] car %d pop-up %s: %zu pod / %zu lid points, hinge (%.3f, %.3f), closed at %d degrees\n", g->type, sd ? "left" : "right", pod.size(), lid.size(), back, hu, closed);
        }
        return pg;
    }
    // (the lead 2026-11-18: "leave them be") only the ZR-1 (120) has the lid turning with its pod (the barrel, below); the
    // Cizeta and RX-7 keep the first version: the box match, their lids only while down
    // (the lead's report 22:11, the ZR-1 mid-spin: "the alignment of the top and bottom pieces is off ... not moving the flat
    // panel but moving the panel with the actual light housing") the barrel search for the ZR-1, but only its housings move:
    // the flat lid panel shows while down, as on the others
    const bool spin = g->type == 120;
    pg.lid_turns = spin;  // (later: "just glue them without that gap": the ZR-1's lid glued to its housing again)
    if (g->type == 116) {  // the Cizeta's two lamps a side, one behind the other: split at the middle of its lids' length
        float f0 = 1e9f, f1 = -1e9f;
        for (std::size_t pi = 0; pi < pg.kind.size(); ++pi)
            if (pg.kind[pi] == 3)
                for (const Vertex &v : mesh.strips[pi].vertices) f0 = std::min(f0, v.x), f1 = std::max(f1, v.x);
        if (f1 > f0) pg.fsplit = 0.5f * (f0 + f1);
        std::fprintf(stderr, "[gt3] car %d pop-ups: two a side, one behind the other, split at %.3f along the car\n", g->type, pg.fsplit);
    }
    if (!spin && pg.by_triangle()) {
        // (the lead 2026-11-18: "redo the damn pivot thing from scratch with all the info you have") the Cizeta: each lamp's raised
        // top panel (night, the lid's own texture) IS its closed lid lifted - the same four corners. The closed pose is the
        // turn that lays the panel exactly on its lid: the corners matched in order along the car, a 2-D least-squares rigid
        // fit in the car's side view, and the one point that turn leaves in place is the pivot. Closed, the panel is the lid
        // (the first frame of the rise is the closed car); every part of the lamp turns with it
        pg.panel.assign(prims.size(), 0);
        std::vector<int> lid_tex;
        for (std::size_t pi = 0; pi < pg.kind.size(); ++pi)
            if (pg.kind[pi] == 3) lid_tex.push_back(prims[pi].texture);
        for (std::size_t pi = 0; pi < pg.kind.size(); ++pi)
            if (pg.kind[pi] == 1 && std::find(lid_tex.begin(), lid_tex.end(), prims[pi].texture) != lid_tex.end()) pg.panel[pi] = 1;
        for (int sd = 0; sd < 4; ++sd) {
            std::vector<std::pair<float, float>> raised, closed;  // (forward, up), the corners
            const auto add = [](std::vector<std::pair<float, float>> &to, const Vertex &v) {
                for (const auto &[f, u] : to)
                    if (std::fabs(f - v.x) < 0.002f && std::fabs(u - v.z) < 0.002f) return;
                to.push_back({v.x, v.z});
            };
            for (std::size_t pi = 0; pi < pg.kind.size(); ++pi) {
                if (prims[pi].gt_pass != 0 || !(pg.panel[pi] || pg.kind[pi] == 3)) continue;
                const StripMesh &st = mesh.strips[pi];
                for (std::size_t t = 0; t + 2 < st.indices.size(); t += 3) {
                    const Vertex &a = st.vertices[st.indices[t]], &b = st.vertices[st.indices[t + 1]], &c = st.vertices[st.indices[t + 2]];
                    if (pg.group(a, b, c, false) != sd) continue;
                    for (const Vertex *v : {&a, &b, &c}) add(pg.kind[pi] == 3 ? closed : raised, *v);
                }
            }
            if (raised.size() < 3 || raised.size() != closed.size()) {
                std::fprintf(stderr, "[gt3] car %d pop-up %d: %zu raised / %zu closed panel corners - no fit\n", g->type, sd, raised.size(), closed.size());
                continue;
            }
            std::sort(raised.begin(), raised.end()), std::sort(closed.begin(), closed.end());
            float rf = 0, ru = 0, cf = 0, cu = 0;
            for (std::size_t q = 0; q < raised.size(); ++q) rf += raised[q].first, ru += raised[q].second, cf += closed[q].first, cu += closed[q].second;
            const float n = static_cast<float>(raised.size());
            rf /= n, ru /= n, cf /= n, cu /= n;
            float sdot = 0, scross = 0;
            for (std::size_t q = 0; q < raised.size(); ++q) {
                const float ax = raised[q].first - rf, ay = raised[q].second - ru, bx = closed[q].first - cf, by = closed[q].second - cu;
                sdot += ax * bx + ay * by, scross += ax * by - ay * bx;
            }
            const float ang = native::exact::atan2(scross, sdot), cs = native::exact::cos(ang), sn = native::exact::sin(ang);
            // closed = R raised + t; the pivot H: (I - R) H = t
            const float tx = cf - (cs * rf - sn * ru), ty = cu - (sn * rf + cs * ru);
            const float a11 = 1 - cs, a12 = sn, a21 = -sn, a22 = 1 - cs, det = a11 * a22 - a12 * a21;
            if (std::fabs(det) < 1e-6f) continue;
            const float hx = (tx * a22 - a12 * ty) / det, hz = (a11 * ty - a21 * tx) / det;
            float err = 0;
            for (std::size_t q = 0; q < raised.size(); ++q) {
                float f = raised[q].first, u = raised[q].second;
                turn(hx, hz, ang, f, u);
                err = std::max(err, native::exact::hypot(f - closed[q].first, u - closed[q].second));
            }
            pg.side[sd] = {true, hx, hz, ang};
            std::fprintf(stderr, "[gt3] car %d pop-up %s%s: the raised panel laid on its lid: pivot (%.3f, %.3f), %.1f degrees (corners within %.1f mm)\n", g->type,
                         sd >= 2 ? "left" : "right", sd & 1 ? " rear" : "", hx, hz, ang * 180.0f / 3.14159265f, err * 1000.0f);
        }
        return pg;
    }
    if (!spin) {
    for (int sd = 0; sd < 4; ++sd) {  // each pod (PopupGeo::group)
        std::vector<Vertex> pod;
        float lid_top = -1e9f, lx0 = 1e9f, lx1 = -1e9f, lid_back_z = 0;
        std::vector<Vertex> cut;  // (the triangles cut at the split: each lamp its own)
        for (std::size_t pi = 0; pi < pg.kind.size(); ++pi) {
            if (!pg.kind[pi]) continue;
            cut.clear();
            pg.cut(mesh.strips[pi], cut, pg.kind[pi] == 1);
            for (std::size_t t = 0; t + 2 < cut.size(); t += 3) {
                if (pg.group(cut[t], cut[t + 1], cut[t + 2], pg.kind[pi] == 1) != sd) continue;
                for (std::size_t q = t; q < t + 3; ++q) {
                    const Vertex &v = cut[q];
                    if (pg.kind[pi] == 1) pod.push_back(v);
                    if (pg.kind[pi] == 3) {
                        if (v.x < lx0) lid_back_z = v.z;
                        lid_top = std::max(lid_top, v.z), lx0 = std::min(lx0, v.x), lx1 = std::max(lx1, v.x);
                    }
                }
            }
        }
        if (pod.empty()) continue;
        float x0 = 1e9f, x1 = -1e9f, z0 = 1e9f, z1 = -1e9f;
        for (const Vertex &v : pod) x0 = std::min(x0, v.x), x1 = std::max(x1, v.x), z0 = std::min(z0, v.z), z1 = std::max(z1, v.z);
        if (lid_top < -1e8f) lid_top = z0 + 0.03f, lx0 = x0, lx1 = x1;  // (no lids found: folded to about its bottom)
        // the closed pose: the turned pod's top at the lids' and its length over theirs (a 5 x 5 grid of hinge points over the
        // pod's side view, -180 .. 180 degrees: the ZR-1's flip about their middle, the RX-7's tilt from the back)
        float best = 1e9f;
        // (the Cizeta's lamps "like the RX7": a hinge at the back of each, at most 60 degrees)
        // (the lead's report 22:19, red lines: each lamp's pivot on the back edge of its own opening, at the bonnet: the hinge
        // fixed there - the lid's rearmost point - and only the turn searched, up to 90 degrees)
        const bool fixed = pg.by_triangle() && lx0 < 1e8f;
        const int fx_max = fixed ? 0 : 4, fz_max = fixed ? 0 : 4, deg_max = fixed ? 90 : 180;
        for (int fx = 0; fx <= fx_max; ++fx)
            for (int fz = 0; fz <= fz_max; ++fz) {
                const float hx = fixed ? lx0 : x0 + 0.25f * static_cast<float>(fx) * (x1 - x0), hz = fixed ? lid_back_z : z0 + 0.25f * static_cast<float>(fz) * (z1 - z0);
                for (int deg = -deg_max; deg <= deg_max; deg += 3) {
                    if (std::abs(deg) < 15) continue;
                    const float ang = static_cast<float>(deg) * 3.14159265f / 180.0f;
                    float top = -1e9f, rx0 = 1e9f, rx1 = -1e9f;
                    for (const Vertex &pv : pod) {
                        const Vertex *v = &pv;
                        float x = v->x, z = v->z;
                        turn(hx, hz, ang, x, z);
                        top = std::max(top, z), rx0 = std::min(rx0, x), rx1 = std::max(rx1, x);
                    }
                    const float score = std::fabs(top - lid_top) + std::fabs(rx0 - lx0) + std::fabs(rx1 - lx1);
                    if (score < best) best = score, pg.side[sd] = {true, hx, hz, ang};
                }
            }
        std::fprintf(stderr, "[gt3] car %d pop-up %s%s: %zu pod vertices, hinge (%.3f, %.3f), closed at %.0f degrees (the lids' top %.3f, %.3f .. %.3f long; fit %.3f)\n",
                     g->type, sd >= 2 ? "left" : "right", sd & 1 ? " rear" : "", pod.size(), pg.side[sd].hx, pg.side[sd].hz, pg.side[sd].angle * 180.0f / 3.14159265f, lid_top, lx0, lx1, best);
    }
        return pg;
    }
    // (the lead's viewer report 2026-11-18 21:42: "the exact moment the popup starts ... not inline with how the car should look":
    // the box match turned the ZR-1's pods 180 degrees, wedges above the bonnet beside the closed lid. GT4 has no motion, only
    // the two models; the motion here works like a real pop-up's: the lid is the pod's top / back and turns with it as one
    // piece) per side: the hinge and closing turn that hide the pod under the lid when closed (its points under the lid's plane,
    // a least-squares fit over the lid) and the lid under the bonnet - or within the pod's own height over it - when open;
    // a 9 x 7 grid of hinge points over the pod and lid's side view, -180 .. 180 degrees (ties: the smaller turn). Offline on
    // the exports: ZR-1 114 degrees about a point under the bonnet, Cizeta 66, RX-7 -36: both ends hidden to 0.0 mm.
    for (int sd = 0; sd < 2; ++sd) {  // [0] right (y < 0), [1] left
        std::vector<std::pair<float, float>> pod, lid;  // (forward, up), base pass parts
        for (std::size_t pi = 0; pi < pg.kind.size(); ++pi) {
            if (!pg.kind[pi] || prims[pi].gt_pass != 0) continue;
            for (const Vertex &v : mesh.strips[pi].vertices)
                if ((v.y >= 0) == (sd == 1)) (pg.kind[pi] == 1 ? pod : lid).push_back({v.x, v.z});
        }
        if (pod.empty() || lid.empty()) continue;
        float mf = 0, mu = 0;
        for (const auto &[f, u] : lid) mf += f, mu += u;
        mf /= static_cast<float>(lid.size()), mu /= static_cast<float>(lid.size());
        float sff = 0, sfu = 0;
        for (const auto &[f, u] : lid) sff += (f - mf) * (f - mf), sfu += (f - mf) * (u - mu);
        const float slope = sff > 1e-9f ? sfu / sff : 0.0f;
        const auto surf = [&](float f) { return mu + slope * (f - mf); };
        float pf0 = 1e9f, pf1 = -1e9f, pu0 = 1e9f, pu1 = -1e9f, F0 = 1e9f, F1 = -1e9f, U1 = -1e9f;
        for (const auto &[f, u] : pod) pf0 = std::min(pf0, f), pf1 = std::max(pf1, f), pu0 = std::min(pu0, u), pu1 = std::max(pu1, u);
        for (const auto &[f, u] : lid) F0 = std::min(F0, f), F1 = std::max(F1, f), U1 = std::max(U1, u);
        F0 = std::min(F0, pf0), F1 = std::max(F1, pf1), U1 = std::max(U1, pu1);
        const float U0 = pu0 - 0.05f;
        float best = 1e9f, best_hidden = 0, best_above = 0;
        // (the lead 2026-11-18: "why not make that same thing spin like the real car?") the C4 Corvette's pods are barrels: lamp
        // on one face, the painted lid on the other, rolled forward 180 degrees about an axle between - the axle at the pod and
        // lid's middle along the car, as high under the pod as keeps both ends hidden (offline: the ZR-1's 6.3 cm under the
        // lid's middle). The Cizeta's and RX-7's lift instead: the search below
        if (g->type == 120) {
            // (the lead 2026-11-18: "how you glued the two pieces of the ZR1's headlights, just glue them without that gap so that
            // the headlight housing doesnt clip the front bumper while spinning") the lid glued flat to the housing's underside:
            // the axle halfway between the lid (its middle) and the housing's bottom, so a half turn puts each exactly where the
            // other was - closed: the lid in its place, the housing tucked right under it; open: the housing in GT4's place, the
            // lid under it; the barrel as small as it can be. The direction: the one keeping the housing behind the axle while it
            // turns (its frontmost point over the turn the least), so it sweeps back, away from the bumper
            float mlf = 0, mlu = 0;
            for (const auto &[f, u] : lid) mlf += f, mlu += u;
            mlf /= static_cast<float>(lid.size()), mlu /= static_cast<float>(lid.size());
            const float hf = mlf, hu = 0.5f * (mlu + pu0);
            float ang = 3.14159265f, front_best = 1e9f;
            for (const float sg : {1.0f, -1.0f}) {
                float front = -1e9f;
                for (int k = 1; k < 8; ++k)
                    for (const auto &[f0, u0] : pod) {
                        float f = f0, u = u0;
                        turn(hf, hu, sg * 3.14159265f * static_cast<float>(k) / 8.0f, f, u);
                        front = std::max(front, f);
                    }
                if (front < front_best) front_best = front, ang = sg * 3.14159265f;
            }
            // (the lead 2026-11-18, after seeing it: "the ZR1's headlights rotate the wrong 180 degrees reverse the direction of
            // spin") the other way from the bumper rule's pick
            ang = -ang;
            best = 0, pg.side[sd * 2] = {true, hf, hu, ang};
            std::fprintf(stderr, "[gt3] car %d pop-up %s: glued barrel, axle (%.3f, %.3f), radius %.3f, %s (its front over the turn %.3f)\n", g->type,
                         sd ? "left" : "right", hf, hu, mlu - hu, ang > 0 ? "sweeping back" : "sweeping forward", front_best);
        }
        for (int i = 0; i <= 8 && best > 0; ++i)
            for (int j = 0; j <= 6; ++j) {
                const float hf = F0 + (F1 - F0) * static_cast<float>(i) / 8.0f, hu = U0 + (U1 - U0) * static_cast<float>(j) / 6.0f;
                for (int deg = -180; deg <= 180; deg += 3) {
                    if (std::abs(deg) < 10) continue;
                    const float ang = static_cast<float>(deg) * 3.14159265f / 180.0f;
                    float hidden = 0, above = 0;
                    for (const auto &[f0, u0] : pod) {
                        float f = f0, u = u0;
                        turn(hf, hu, ang, f, u);
                        hidden += std::max(0.0f, u - surf(f) + 0.003f);
                    }
                    for (const auto &[f0, u0] : lid) {
                        float f = f0, u = u0;
                        turn(hf, hu, -ang, f, u);
                        above += std::max(0.0f, u - std::max(surf(f), f >= pf0 - 0.02f && f <= pf1 + 0.02f ? pu1 : -9.0f));
                    }
                    hidden /= static_cast<float>(pod.size()), above /= static_cast<float>(lid.size());
                    const float score = 20.0f * hidden + 20.0f * above + 0.01f * static_cast<float>(std::abs(deg)) / 180.0f;
                    if (score < best) best = score, best_hidden = hidden, best_above = above, pg.side[sd * 2] = {true, hf, hu, ang};
                }
            }
        std::fprintf(stderr, "[gt3] car %d pop-up %s: %zu pod / %zu lid vertices, hinge (%.3f, %.3f), closed at %.0f degrees (closed pod over the lid %.1f mm, open lid showing %.1f mm)\n",
                     g->type, sd ? "left" : "right", pod.size(), lid.size(), pg.side[sd * 2].hx, pg.side[sd * 2].hz, pg.side[sd * 2].angle * 180.0f / 3.14159265f,
                     best_hidden * 1000.0f, best_above * 1000.0f);
    }
    return pg;
}
// a car's pods: 0 down .. 1 up (its CarRenderInfo; lit: NFS's headlights on); -1 not a pop-up car
struct PopupState {
    float pos = 0;
    double last_lit = -1e9, at = 0;
    std::uint64_t frame = 0;
};
float popup_pos(std::uint32_t ri, bool lit, float rise = kPopupRise) {
    static std::map<std::uint32_t, PopupState> cars;
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const std::uint64_t f = ps2::frame_count();
    auto it = cars.find(ri);
    if (it == cars.end() || f - it->second.frame > 30) {  // first seen (or again after a while: a new car in that CarRenderInfo)
        PopupState st;
        st.pos = lit ? 1.0f : 0.0f, st.last_lit = lit ? now : -1e9, st.at = now, st.frame = f;
        cars[ri] = st;
        return st.pos;
    }
    PopupState &st = it->second;
    if (st.frame == f) return st.pos;  // (once a frame)
    const float dt = static_cast<float>(std::clamp(now - st.at, 0.0, 0.1));
    st.at = now, st.frame = f;
    if (lit) st.last_lit = now;
    const float target = lit || now - st.last_lit < kPopupHold ? 1.0f : 0.0f;
    st.pos = target > st.pos ? std::min(target, st.pos + dt / rise) : std::max(target, st.pos - dt / rise);
    return st.pos;
}
float g_popup = -1.0f;  // the body being put in: its pods' position (-1: no pop-ups)

// (M-100, the lead: the lamps) NFS's light flares of a GT car at the GT body's own lamps: CarRenderInfo::CreateCarLightFlares
// put them at the model car's lamp markers (the 190 E's third brake light glowed mid boot lid, the reversing lights under its
// bumper). The CarRenderInfo's LightFlareList (+0x368: a bTList, HeadNode Next / Prev) holds eLightFlares (0x50: Enabled +0xC,
// Type +0xD - 0 headlight, 1 third brake / reverse, 2 brake -, Position +0x30, relative to the body's pivot as the mesh is):
// each moved to the middle of the body's lamp parts on its side (head lamps: role 3, the importer's front lenses; tail lamps:
// roles 4 / 5), one with nothing to go to (a centre flare on a car without a centre lamp) switched off. Every frame (cheap).
std::uint32_t render_info_of(std::uint32_t model) {
    for (std::uint32_t k = 0; k < 4; ++k) {
        if (model < 0x40u + 0x18u * k) break;
        const std::uint32_t ri = model - 0x40u - 0x18u * k, used = ri + 0x2B0u, table = ri + 0x560u;
        const std::uint32_t mapped_brake = ps2::ld32(used + 0x50u + 8u);
        if (mapped_brake && ps2::ld32(table + 10u * 0x1Cu) == mapped_brake && ps2::ld32(table + 8u * 0x1Cu) == ps2::ld32(used + 0x50u)) return ri;
    }
    return 0;
}
// (M-100) a part in the car's front half (its vertices' mean ahead of the middle: x forward). GT4's lit / unlit twins (roles
// 4 / 5) are lamps at either end - the Lotus Carlton's are its headlights: they go with NFS's headlights, not its brake lights
bool front_part(const SolidMesh &mesh, std::size_t pi) {
    if (pi >= mesh.strips.size() || mesh.strips[pi].vertices.empty()) return false;
    const StripMesh &strip = mesh.strips[pi];
    if (strip.front < 0) {  // (kept with the strip: its vertices do not change once it is made; a posed copy asks anew)
        float x = 0;
        for (const Vertex &v : strip.vertices) x += v.x;
        strip.front = x > 0 ? 1 : 0;
    }
    return strip.front != 0;
}
// a part's lamp role (Prim::role's 3 head lamp lens, 4 / 5 lit / unlit twin, 6 tail lamp lens; else its file role).
// (2026-11-18, the headlights) a pass list file (version 3: NFS_GT_NATIVE=1) has no lamp roles: its own marks instead -
// GT4's lit / unlit lamp twins (branch bits 4 / 8) as roles 4 / 5, a night-branch part at the front (GT4's lit headlight
// units) as a head lamp, a tail lamp lens (the exporter's reflectivity factor < 1 in material row 0's w) as role 6;
// base and colour passes only (a layer is the same geometry again)
int lamp_role(const SolidMesh &mesh, const std::vector<Prim> &prims, std::size_t pi) {
    const Prim &q = prims[pi];
    if (q.gt_pass < 0) return q.role;
    if (q.gt_pass != 0 && q.gt_pass != 1) return 0;
    if (q.gt_branch & 8) return 4;
    if (q.gt_branch & 4) return 5;
    if ((q.gt_branch & 2) && !(q.gt_branch & 1) && front_part(mesh, pi)) return 3;
    if (q.gt_rows[3] > 0.0f && q.gt_rows[3] < 0.999f && !front_part(mesh, pi)) return 6;
    return 0;
}

// (the lead 2026-11-27, the 911 GT3 at night under RT: "the headlights have like a black surround to them") the parts of a
// head lamp unit: the head lamp parts (role 3; the front lit / unlit twins) and every other part inside their box on that
// side (1 cm round it: GT3's chrome reflector and projector behind the lens, GT4's unit art) but the paint and its surround
// (roles 1, 8) and the inner skin (2). They light up with the headlights (flag 0x200000), self-lit under RT as without it
// (gpu_renderer.cpp fs_s_compose_rt), not lit by the night's dark ambient. Per mesh, once
// (2026-11-27) a body without lamp roles (a GT3 body: the 911 GT3's file has none) - its main head lamps from the lamp table:
// per side the head points within 10 cm of its highest (the 911 GT3: the two in the unit, not the bumper lamp 3 cm lower and
// 18 cm away); in the table's frame (nose +z, as lamps.txt)
std::array<std::vector<std::array<float, 3>>, 2> main_heads(const std::vector<std::pair<int, std::array<float, 3>>> &lamps) {
    std::array<std::vector<std::array<float, 3>>, 2> out;
    for (int s = 0; s < 2; ++s) {
        const std::array<float, 3> *top = nullptr;
        for (const auto &[k, q] : lamps)
            if (k == 1 && (q[0] >= 0) == (s == 1) && (!top || q[1] > (*top)[1])) top = &q;
        if (!top) continue;
        for (const auto &[k, q] : lamps) {
            if (k != 1 || (q[0] >= 0) != (s == 1)) continue;
            const float d = native::exact::hypot(q[0] - (*top)[0], q[1] - (*top)[1], q[2] - (*top)[2]);
            if (d < 0.10f) out[static_cast<std::size_t>(s)].push_back(q);
        }
    }
    return out;
}

bool head_unit(const SolidMesh &mesh, const std::vector<Prim> &prims, std::size_t pi, const std::vector<std::pair<int, std::array<float, 3>>> &lamps,
               const Fit &ft) {
    static std::mutex m;
    static std::map<std::uint64_t, std::vector<bool>> cache;  // (by ObjectId: object_id.hpp)
    std::lock_guard lock(m);
    if (cache.size() > 256) cache.clear();
    auto [it, fresh] = cache.try_emplace(mesh.oid.id);
    std::vector<bool> &in = it->second;
    const std::size_t n = std::min(prims.size(), mesh.strips.size());
    if (fresh || in.size() != n) {  // (a mesh freed and another at its address: its size tells, mostly)
        in.assign(n, false);
        float lo[2][3], hi[2][3];
        bool any[2] = {false, false};
        for (int s = 0; s < 2; ++s)
            for (int k = 0; k < 3; ++k) lo[s][k] = 1e9f, hi[s][k] = -1e9f;
        for (std::size_t i = 0; i < n; ++i) {
            const int role = lamp_role(mesh, prims, i);
            if (!(role == 3 || ((role == 4 || role == 5) && front_part(mesh, i)))) continue;
            in[i] = true;
            for (const Vertex &v : mesh.strips[i].vertices) {
                const int s = v.y >= 0 ? 1 : 0;
                const float p[3] = {v.x, v.y, v.z};
                for (int k = 0; k < 3; ++k) lo[s][k] = std::min(lo[s][k], p[k]), hi[s][k] = std::max(hi[s][k], p[k]);
                any[s] = true;
            }
        }
        // no head lamp parts (a GT3 body: one part a texture, both sides' units in one): the parts (not the paint) whose
        // vertices lie at the main head lamps - half within 12 cm across / up of one and behind it, up to 60 cm back (the lamp
        // points are moved out to the body's front, read_body: the 911 GT3's 30 cm ahead of its units) and 5 cm ahead: the units'
        // reflector, projector and housing (the 911 GT3's 53 %: its
        // indicator in it), not the bumper or the bonnet (its strip between the lamps 46 %, the bonnet 24 %). The lamps fitted as the body's vertices (place_flares' fitted points before
        // the rake and lowering: the mesh's frame, x forward, y left, z up)
        if (!any[0] && !any[1]) {
            const auto heads = main_heads(lamps);
            std::vector<std::array<float, 3>> qs;
            for (const auto &side : heads)
                for (const auto &h : side) {
                    const float gf = -h[2] - ft.mid_f, gu = h[1] - ft.bottom, gl = -h[0] - ft.mid_l;
                    std::array<float, 3> q;
                    for (int c = 0; c < 3; ++c) q[static_cast<std::size_t>(c)] = ft.off[c] + ft.scale * (ft.f[c] * gf + ft.u[c] * gu + ft.l[c] * gl);
                    qs.push_back(q);
                }
            if (std::getenv("NFS_GT_LAMP_LOG"))
                for (const auto &q : qs) std::fprintf(stderr, "[gt3] main head lamp fitted at (%.3f %.3f %.3f)\n", q[0], q[1], q[2]);
            for (std::size_t i = 0; i < n && !qs.empty(); ++i) {
                // (the part's own vertices: its triangles' - a GT3 body's parts share one vertex list)
                const auto &st = mesh.strips[i];
                if (prims[i].role == 1 || prims[i].role == 2 || prims[i].role == 8 || st.vertices.empty()) continue;
                std::vector<const Vertex *> vs;
                if (st.indices.empty())
                    for (const Vertex &v : st.vertices) vs.push_back(&v);
                else {
                    std::vector<bool> used(st.vertices.size(), false);
                    for (const std::uint16_t k : st.indices)
                        if (k < used.size() && !used[k]) used[k] = true, vs.push_back(&st.vertices[k]);
                }
                std::size_t near = 0;
                for (const Vertex *pv : vs)
                    for (const Vertex &v = *pv; const auto &q : qs)
                        if (v.x > q[0] - 0.6f && v.x < q[0] + 0.05f && std::fabs(v.y - q[1]) < 0.12f && std::fabs(v.z - q[2]) < 0.12f) {
                            ++near;
                            break;
                        }
                in[i] = near * 2 >= vs.size();
                if (std::getenv("NFS_GT_LAMP_LOG")) {  // (debugging) every part's box
                    float lo3[3] = {1e9f, 1e9f, 1e9f}, hi3[3] = {-1e9f, -1e9f, -1e9f};
                    for (const Vertex *pv : vs) {
                        const float p3[3] = {pv->x, pv->y, pv->z};
                        for (int c = 0; c < 3; ++c) lo3[c] = std::min(lo3[c], p3[c]), hi3[c] = std::max(hi3[c], p3[c]);
                    }
                    std::fprintf(stderr, "[gt3] part %zu texture %d: %zu vertices, box (%.3f %.3f %.3f)..(%.3f %.3f %.3f)\n", i, prims[i].texture, vs.size(), lo3[0], lo3[1], lo3[2],
                                 hi3[0], hi3[1], hi3[2]);
                }
                if (std::getenv("NFS_GT_LAMP_LOG") && near)  // (debugging) the parts with vertices at the main head lamps
                    std::fprintf(stderr, "[gt3] head unit? part %zu role %d: %zu of %zu vertices at the main head lamps: %s\n", i, prims[i].role, near, vs.size(),
                                 in[i] ? "lit with the headlights" : "no");
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            const int role = prims[i].role;
            if (in[i] || role == 1 || role == 2 || role == 8 || mesh.strips[i].vertices.empty() || !front_part(mesh, i)) continue;
            float c[3] = {0, 0, 0};
            for (const Vertex &v : mesh.strips[i].vertices) c[0] += v.x, c[1] += v.y, c[2] += v.z;
            const float k1 = 1.0f / static_cast<float>(mesh.strips[i].vertices.size());
            const int s = c[1] >= 0 ? 1 : 0;
            if (!any[s]) continue;
            bool inside = true;
            for (int k = 0; k < 3; ++k) inside = inside && c[k] * k1 >= lo[s][k] - 0.01f && c[k] * k1 <= hi[s][k] + 0.01f;
            in[i] = inside;
        }
    }
    return pi < in.size() && in[pi];
}

// NFS_GT_HEAD_TABLE=1: the head glows at the lamp table's head lamps, one flare each (before 2026-11-27); else one a side
// at the middle of the head lamp parts (place_flares) and no head flares added for the table (add_lamp_flares)
const std::vector<std::pair<int, std::array<float, 3>>> &lamp_table(const Car &c) { return c.lights.has ? c.lights.lamps : c.body.lamps; }
int g_lights_saved = 0;  // counts poll_lights' reads
bool lamp_eyes(const Car &c) { return c.lights.has || c.body.lamp_eyes; }  // (every head lamp of the table has its own glint)
// the car's pedal and its lights switch, as CarRenderInfo::Render reads them (release: Car +0x2C the driver, its Brake +0x218; Car::HeadlightsState +0x834)
bool pedal_down(std::uint32_t ri) {
    const std::uint32_t car = ri ? ps2::ld32(ri) : 0, driver = car ? ps2::ld32(car + 0x2Cu) : 0;
    return driver && std::bit_cast<float>(ps2::ld32(driver + 0x218u)) > 0.05f;
}
bool headlights_switched(std::uint32_t ri) {
    const std::uint32_t car = ri ? ps2::ld32(ri) : 0;
    return car && ps2::ld32(car + 0x834u) != 0;
}

// (the lead 2026-12-17) two kinds of his own, head glows (type 0) of ours marked in the flare's Name (+0x10, empty in the game's): 'F' a fog light - (50 % since: "lets do 50") "40% of the
// brightness of the mains (using horn will not increase intensity) ... angled at 19 degrees out for the respective side" - and 'S' a semi headlight - "point the
// straight way, be 75% of headlights" (per car: Lights::semi), brighter with the horn as they are. The game's Render does not draw them: car_render does
constexpr float kFogLevel = 0.5f, kFogOut = 19.0f * 3.14159265f / 180.0f, kHeadGlow = 0.75f;  // (kHeadGlow: CarRenderInfo::Render's headlights on by themselves; the horn: 1)
char own_kind(std::uint32_t flare) { const char t = static_cast<char>(ps2::ld8(flare + 0x10u)); return t == 'F' || t == 'S' ? t : '\0'; }

// a game car's lights (his file exports/vanilla_lights/nfs_<BaseModelName>_LIGHTS.txt; our police cars nfs_cop_<CAR>), by car type: filled for the types seen
struct GameCarLights {
    std::string path;
    Car::Lights lights;
};
std::map<std::int32_t, GameCarLights> g_game_lights;
// the lights of a car by his file, nullptr: none (the game's own)
const Car::Lights *own_lights(std::int32_t type) {
    if (const Car *c = car_of(type)) return c->lights.has ? &c->lights : nullptr;
    const auto it = g_game_lights.find(type);
    return it != g_game_lights.end() && it->second.lights.has ? &it->second.lights : nullptr;
}

// (his file) a side's rear glints (type 1 flares) in order: each tail light (with a brake light on its place, 3 cm: the one flare is both), then the brake lights of
// their own. side: 0 right, 1 left, 2 the middle
struct RearLamp { std::array<float, 3> at; bool tail, brake; };
int lamp_side(const std::array<float, 3> &q) { return std::fabs(q[1]) < 0.15f ? 2 : q[1] >= 0 ? 1 : 0; }
std::vector<RearLamp> rear_lamps(const std::vector<std::pair<int, std::array<float, 3>>> &at, int side) {
    std::vector<RearLamp> out;
    for (const int kind : {2, 3})
        for (const auto &[k, q] : at) {
            if (k != kind || lamp_side(q) != side) continue;
            RearLamp *same = nullptr;
            for (RearLamp &l : out)
                if (native::exact::hypot(l.at[0] - q[0], l.at[1] - q[1], l.at[2] - q[2]) < 0.03f) same = &l;
            if (same) (kind == 2 ? same->tail : same->brake) = true;
            else out.push_back({q, kind == 2, kind == 3});
        }
    return out;
}
bool g_own_fog = false, g_own_semi = false;  // (car_render) the car drawn: its fog / semi lights lit now
float g_own_semi_level = 0;
bool g_own_tail = false;                  // (car_render) the car drawn: its tail lights on by themselves now, by his file
std::vector<std::uint32_t> g_tail_only;  // its flares that stay at the passive glow while braking (tail lights without a brake light on their place)

using Placed = std::vector<std::pair<int, std::array<float, 3>>>;
// a game car's lights in its body's frame: the file's (right, up, back) -> the model's (forward, left, up). (The disc's markers are off it by the body's pivot - the
// McLaren F1's 0.15, 0, -0.49 - which CreateCarLightFlares takes off and gt_viewer.py game_lights before the file is written)
Placed game_car_lamps(const Car::Lights &l) {
    Placed at;
    for (const auto &[k, p] : l.lamps) at.push_back({k, {-p[2], -p[0], p[1]}});
    return at;
}
// the kinds of flare his file's lights are given out to: 0 head, 1 rear (tail / brake), 2 reverse, 3 fog, 4 semi; -1: none of them
int own_group(std::uint32_t flare) {
    const int type = ps2::ld8(flare + 0xDu);
    if (type > 2) return -1;
    const char t = own_kind(flare);
    return t == 'F' ? 3 : t == 'S' ? 4 : type;
}
int own_side(int group, float y) { return (group == 1 || group == 2) && std::fabs(y) < 0.15f ? 2 : y >= 0 ? 1 : 0; }
// his lights by group and side (0 right, 1 left, 2 the middle)
using OwnLamps = std::array<std::array<std::vector<RearLamp>, 3>, 5>;
OwnLamps own_lamps(const Placed &at) {
    OwnLamps out;
    for (std::size_t sd = 0; sd < 3; ++sd) out[1][sd] = rear_lamps(at, static_cast<int>(sd));
    for (const auto &[k, q] : at)
        if (const int group = k == 1 ? 0 : k == 4 ? 2 : k == 5 ? 3 : k == 6 ? 4 : -1; group >= 0)
            out[static_cast<std::size_t>(group)][static_cast<std::size_t>(own_side(group, q[1]))].push_back({q, false, false});
    return out;
}
void put_flare(std::uint32_t node, const std::array<float, 3> &q) {
    for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(node + 0x30u + 4u * k, std::bit_cast<std::uint32_t>(q[k]));
}
// every flare of the car at his places (add_lamp_flares made as many as he has lights; what is over is off)
void place_own(std::uint32_t ri, const Placed &at, float popup, bool lamps_on) {
    const OwnLamps lamps = own_lamps(at);
    std::size_t given[5][3] = {};
    const std::uint32_t list = ri + 0x368u;
    std::uint32_t node = ps2::ld32(list);
    for (int guard = 0; node && node != list && guard < 64; ++guard, node = ps2::ld32(node)) {
        const int type = ps2::ld8(node + 0xDu), group = own_group(node);
        const float y = std::bit_cast<float>(ps2::ld32(node + 0x34u));
        if (type == 7 || type == 8) {  // (the beams / a police car's headlight flashes: the side's headlights' middle)
            const std::vector<RearLamp> &h = lamps[0][y >= 0 ? 1 : 0];
            std::array<float, 3> mid{};
            for (const RearLamp &l : h)
                for (std::size_t k = 0; k < 3; ++k) mid[k] += l.at[k] / static_cast<float>(h.size());
            if (!h.empty()) put_flare(node, mid);
            continue;
        }
        if (group < 0) continue;
        const std::size_t gr = static_cast<std::size_t>(group), sd = static_cast<std::size_t>(own_side(group, y)), n = given[gr][sd]++;
        if (n >= lamps[gr][sd].size()) {
            ps2::st8(node + 0xCu, 0);
            continue;
        }
        const RearLamp &l = lamps[gr][sd][n];
        put_flare(node, l.at);
        bool lit = true;
        if (group == 1) {
            lit = (l.tail && g_own_tail) || (l.brake && pedal_down(ri));
            if (l.tail && !l.brake) g_tail_only.push_back(node);
        }
        if (group == 0 && popup >= 0.0f) {  // (pop-ups: none while the pods move; on once they are up)
            if (popup < 1.0f) ps2::st8(node + 0xCu, 0);
            else if (lamps_on) ps2::st8(node + 0xCu, 1);
            continue;
        }
        ps2::st8(node + 0xCu, lit ? 1 : 0);
    }
}
// a game car's flares as the game made them, kept the first time we move one, and put back when his file is taken away ("Game's own"). A flare not where we left it
// is a new one in the same memory (another car)
struct KeptFlare { std::uint32_t name, was[3], put[3]; };
std::unordered_map<std::uint32_t, KeptFlare> g_kept_flares;
void game_car_flares(std::uint32_t ri, const Car::Lights *own) {
    if (!own && g_kept_flares.empty()) return;
    const std::uint32_t list = ri + 0x368u;
    const auto each = [&](const auto &f) {
        std::uint32_t node = ps2::ld32(list);
        for (int guard = 0; node && node != list && guard < 64; ++guard, node = ps2::ld32(node)) f(node);
    };
    const auto same = [](std::uint32_t node, const KeptFlare &k) {
        return ps2::ld32(node + 8u) == k.name && ps2::ld32(node + 0x30u) == k.put[0] && ps2::ld32(node + 0x34u) == k.put[1] && ps2::ld32(node + 0x38u) == k.put[2];
    };
    if (!own) {
        each([&](std::uint32_t node) {
            const auto it = g_kept_flares.find(node);
            if (it == g_kept_flares.end()) return;
            if (same(node, it->second)) {
                for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(node + 0x30u + 4u * k, it->second.was[k]);
                ps2::st8(node + 0xCu, ps2::ld8(node + 0x11u) == 'A' ? 0 : 1);  // (one we added: off)
            }
            g_kept_flares.erase(it);
        });
        return;
    }
    each([&](std::uint32_t node) {
        const auto it = g_kept_flares.find(node);
        if (it != g_kept_flares.end() && same(node, it->second)) return;
        KeptFlare &k = g_kept_flares[node];
        k.name = ps2::ld32(node + 8u);
        for (std::uint32_t c = 0; c < 3; ++c) k.was[c] = ps2::ld32(node + 0x30u + 4u * c);
    });
    place_own(ri, game_car_lamps(*own), -1.0f, true);
    each([&](std::uint32_t node) {
        KeptFlare &k = g_kept_flares[node];
        for (std::uint32_t c = 0; c < 3; ++c) k.put[c] = ps2::ld32(node + 0x30u + 4u * c);
    });
}

bool head_table() {
    static const bool on = std::getenv("NFS_GT_HEAD_TABLE") != nullptr;
    return on;
}

void place_flares(std::uint32_t model, const SolidMesh &mesh, const std::vector<Prim> &prims) {
    const std::uint32_t ri = render_info_of(model);
    if (!ri) return;
    struct Acc {
        float s[3] = {0, 0, 0};
        int n = 0;
    };
    Acc head[2], brake[2], centre;  // [0] right (y < 0), [1] left; centre: a centre lamp (a third brake light)
    Acc lit[2], lit_centre;  // (2026-11-22) the rear lamp parts whose texture switches when lit (role 4: GT4's lit twins)
    // (the lead 2026-11-22: "rear lights have ambient and braking mode right? check that in GT4") GT4's rear lamps: day (time-of-
    // day branch 0), ambient (branch 1, the night parts at the back: lit while the lights are on) and braking (the tail_lamp_on
    // twins); the glow at the ambient parts' middle, the braking parts' while the brakes are on
    Acc amb[2], amb_centre;
    for (std::size_t pi = 0; pi < prims.size() && pi < mesh.strips.size(); ++pi) {
        const int role = lamp_role(mesh, prims, pi);
        if (role != 3 && role != 4 && role != 5 && role != 6) continue;
        // a centre lamp: a lit / unlit twin (roles 4 / 5) narrower than 0.5 m about the middle (the M3's third brake light); one
        // part holding both tail lamps (the M3's, a material) is split by side, vertex by vertex
        float wide = 0;
        for (const Vertex &v : mesh.strips[pi].vertices) wide = std::max(wide, std::fabs(v.y));
        const bool front = role == 3 || ((role == 4 || role == 5) && front_part(mesh, pi));
        const bool middle = (role == 4 || role == 5) && !front && !mesh.strips[pi].vertices.empty() && wide < 0.25f;
        for (const Vertex &v : mesh.strips[pi].vertices) {
            Acc &a = middle ? centre : (front ? head : brake)[v.y >= 0 ? 1 : 0];
            a.s[0] += v.x, a.s[1] += v.y, a.s[2] += v.z, ++a.n;
            if (role == 4 && !front) {
                Acc &l = middle ? lit_centre : lit[v.y >= 0 ? 1 : 0];
                l.s[0] += v.x, l.s[1] += v.y, l.s[2] += v.z, ++l.n;
            }
        }
    }
    for (std::size_t pi = 0; pi < prims.size() && pi < mesh.strips.size(); ++pi) {
        const Prim &q = prims[pi];
        if (q.gt_pass != 0 && q.gt_pass != 1) continue;
        if (!(q.gt_branch & 2) || (q.gt_branch & 1) || (q.gt_branch & 8) || front_part(mesh, pi)) continue;  // (ambient: night, rear, not the brake twin)
        float wide = 0;
        for (const Vertex &v : mesh.strips[pi].vertices) wide = std::max(wide, std::fabs(v.y));
        for (const Vertex &v : mesh.strips[pi].vertices) {
            Acc &a = wide < 0.25f ? amb_centre : amb[v.y >= 0 ? 1 : 0];
            a.s[0] += v.x, a.s[1] += v.y, a.s[2] += v.z, ++a.n;
        }
    }
    const bool braking_now = g_lamps >= 0 && (g_lamps & 2) && ps2::ld32(game::InGameFlag);
    const std::uint32_t list = ri + 0x368u;
    std::uint32_t node = ps2::ld32(list);
    // NFS_GT_FLARE_LOG=1: each car's flares once (type, name hash, where NFS put it, on / off), and their on / off as it changes -
    // which NFS flare is which (types 7 / 8 are HEADLIGHT_LEFT / _RIGHT; the draw code lights type 2 with the brakes)
    if (static const bool flog = std::getenv("NFS_GT_FLARE_LOG") != nullptr; flog) {
        static std::map<std::uint32_t, std::uint64_t> seen;  // flare -> its on / off bits last logged
        std::uint32_t n = ps2::ld32(list);
        for (int guard = 0; n && n != list && guard < 64; ++guard, n = ps2::ld32(n)) {
            const std::uint64_t st = ps2::ld8(n + 0xCu) | static_cast<std::uint64_t>(g_lamps & 3) << 8;
            auto it = seen.find(n);
            if (it != seen.end() && it->second == st) continue;
            seen[n] = st;
            std::fprintf(stderr, "[flare] car %d ri %08X flare %08X: type %d hash %08X at (%.2f, %.2f, %.2f) enabled %d; lamps head %d brake %d\n", g->type, ri, n,
                         ps2::ld8(n + 0xDu), ps2::ld32(n + 8u), std::bit_cast<float>(ps2::ld32(n + 0x30u)), std::bit_cast<float>(ps2::ld32(n + 0x34u)),
                         std::bit_cast<float>(ps2::ld32(n + 0x38u)), ps2::ld8(n + 0xCu), g_lamps & 1, (g_lamps >> 1) & 1);
        }
    }
    // (H-COPS, the XJ220 police car) a police car on a GT body: its roof bar's flashing lights (cop_skins.cpp's flares, types
    // 4 / 5 / 6, in the bar file's order) at the bar's markers, fitted as the body's vertices and the lamp table's points -
    // the markers are on the body file's car (NFS's axes: x forward, y left, z up -> the file's (-y, z, -x))
    if (g->mesh && native::cop_skins::gt_marker(g->type, 0, nullptr)) {
        const Fit &ft = g->fit;
        const float rc = native::exact::cos(g->body_pitch), rs = native::exact::sin(g->body_pitch);
        int at_marker = 0;
        std::uint32_t n = ps2::ld32(list);
        for (int guard = 0; n && n != list && guard < 64; ++guard, n = ps2::ld32(n)) {
            const int type = ps2::ld8(n + 0xDu);
            if (type < 4 || type > 6) continue;
            float m[3];
            if (!native::cop_skins::gt_marker(g->type, at_marker++, m)) break;
            const float p[3] = {-m[1], m[2], -m[0]};
            const float gf = -p[2] - ft.mid_f, gu = p[1] - ft.bottom, gl = -p[0] - ft.mid_l;
            float q[3];
            for (int c = 0; c < 3; ++c) q[c] = ft.off[c] + ft.scale * (ft.f[c] * gf + ft.u[c] * gu + ft.l[c] * gl);
            const float x = q[0], z = q[2];
            q[0] = rc * x + rs * z + g->pitch_x * (1 - rc);
            q[2] = -rs * x + rc * z + rs * g->pitch_x - g->body_lower;
            for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(n + 0x30u + 4u * k, std::bit_cast<std::uint32_t>(q[k]));
        }
    }
    if (!lamp_table(*g).empty() && g->mesh) {
        // (the lead 2026-11-18: "applying position for the nfs' light sources for headlights and taillights") GT4's own lamp
        // table: each lamp's flare point fitted as the body's vertices (fitted(): forward / up / left about the GT body's
        // middle, scaled, onto the NFS model car's box); NFS's flares given out in GT4's order per side - head lamps (type 0)
        // to GT4's head lamps, brake lamps (type 1) to its brake lamps, reverse lamps (type 2) to its tail lamps, a centre flare (|y| < 0.15)
        // to a centre brake lamp (a third brake light) or off. GT4 lamps beyond the NFS car's flares stay without one (logged)
        const Fit &ft = g->fit;
        std::vector<std::pair<int, std::array<float, 3>>> at;
        // (the lead 2026-11-18: "maybe its a height issue?") the body is drawn lowered (body_lower, along its up axis) and raked
        // (body_pitch about pitch_x, + nose down: substitute's matrix) - the lamps the same, in the CarRenderInfo's own frame
        const float rc = native::exact::cos(g->body_pitch), rs = native::exact::sin(g->body_pitch);
        for (const auto &[k, p] : lamp_table(*g)) {
            const float gf = -p[2] - ft.mid_f, gu = p[1] - ft.bottom, gl = -p[0] - ft.mid_l;
            std::array<float, 3> q;
            for (int c = 0; c < 3; ++c) q[static_cast<std::size_t>(c)] = ft.off[c] + ft.scale * (ft.f[c] * gf + ft.u[c] * gu + ft.l[c] * gl);
            const float x = q[0], z = q[2];
            q[0] = rc * x + rs * z + g->pitch_x * (1 - rc);
            q[2] = -rs * x + rc * z + rs * g->pitch_x - g->body_lower;
            // (the lead 2026-12-13: "lights dont sit on the headlight, they sit either back or front ... you can estimate the
            // position per car by looking at the headlight texture") a GT4 import's head lamps are no longer GT4's table
            // points (7 - 20 cm behind the lit surface on nearly every car) but the "eyes" of its lights-on texture, written
            // into lamps.txt by scripts/gt4_lamp_eyes.py - used as they are (a step further out to the lens over them, tried,
            // put the glints 7 cm ahead of the lamps)
            at.push_back({k, q});
        }
        if (g->lights.has) return place_own(ri, at, g_popup, g_lamps >= 0 && (g_lamps & 1));
        int given[2][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}};  // [side][lamp kind]: GT4 lamps handed out so far
        int flares = 0;
        // (the lead 2026-11-22, the 190 E's tail glints off its lamps: "the midpoint of wherever the texture is updated will
        // be the glint position, for the taillights") the tail / brake flares at the middle of the lamp parts that light up
        // (GT4's lit twins, role 4; else every rear lamp part, roles 5 / 6), per side, one flare a side (the rest off: GT4's
        // several brake lamps a side were several flares on one lamp now); the centre flare at the centre lamp's. Head
        // lamps keep GT4's table. NFS_GT_TAIL_TABLE=1: the table for the tails too (before)
        static const bool tail_table = std::getenv("NFS_GT_TAIL_TABLE") != nullptr;
        // (the lead 2026-11-22: "I had hand tuned every car's rake, ride height ... the SL 55 had the same issue") the parts'
        // middle where the body is drawn: lowered (body_lower, the fit page's height in it) and raked (body_pitch, its rake
        // in it) as the table's points
        const auto mid = [&](const Acc &a) {
            const float x = a.s[0] / a.n, y_ = a.s[1] / a.n, z = a.s[2] / a.n;
            return std::array<float, 3>{rc * x + rs * z + g->pitch_x * (1 - rc), y_, -rs * x + rc * z + rs * g->pitch_x - g->body_lower};
        };
        bool tail_used[2] = {false, false};
        bool head_used[2] = {false, false};
        Acc main_at[2];  // (a body without head lamp parts) its main head lamps, fitted: the table's points within 10 cm of the side's highest
        std::vector<std::array<float, 3>> main_pts[2];  // (2026-12-13) each of them: a head glow of its own
        std::size_t main_given[2] = {0, 0};
        for (int sd = 0; sd < 2; ++sd) {
            const std::array<float, 3> *top = nullptr;
            for (const auto &[k, q] : at)
                if (k == 1 && (q[1] >= 0) == (sd == 1) && (!top || q[2] > (*top)[2])) top = &q;
            // (2026-12-13) the side's main head lamps: a GT4 table (a pass-list body) - its head lamps within 8 cm of the
            // highest's height (fog / bumper lamps sit 20 - 30 cm lower: the Clio 0.21 for 0.52, the SL 55 0.21 for 0.47, the
            // XJ220 0.27 for 0.47; a unit's lamps level - the SL 55's twins 16 cm apart, the Vantage's three over 22 cm); else
            // (a GT3 table, the W12's) those within 15 cm of the highest (the 911 GT3's bumper lamp: 3 cm lower, 18 cm away)
            if (top)
                for (const auto &[k, q] : at)
                    if (k == 1 && (q[1] >= 0) == (sd == 1) &&
                        (lamp_eyes(*g) ? true : g->body.gtcar ? (*top)[2] - q[2] < 0.08f
                                        // (in the table's own metres: the W12's twins are 14.3 cm apart, 15.0 fitted - one of them fell out)
                                        : native::exact::hypot(q[0] - (*top)[0], q[1] - (*top)[1], q[2] - (*top)[2]) < 0.16f * ft.scale))
                        main_at[sd].s[0] += q[0], main_at[sd].s[1] += q[1], main_at[sd].s[2] += q[2], ++main_at[sd].n, main_pts[sd].push_back(q);
        }
        const Acc &centre_acc = centre;
        if (static std::map<int, int> told; std::getenv("NFS_GT_LAMP_LOG") && told[g->type]++ < 1) {  // (debugging) the head glow's candidates
            for (int sd = 0; sd < 2; ++sd) {
                if (head[sd].n) {
                    const std::array<float, 3> q = mid(head[sd]);
                    std::fprintf(stderr, "[gt3] car %d head side %d: the lit parts' middle (%.3f, %.3f, %.3f) of %d vertices\n", g->type, sd, static_cast<double>(q[0]), static_cast<double>(q[1]), static_cast<double>(q[2]), head[sd].n);
                }
                for (const auto &[k, q] : at)
                    if (k == 1 && (q[1] >= 0) == (sd == 1))
                        std::fprintf(stderr, "[gt3] car %d head side %d: the table's lamp (%.3f, %.3f, %.3f)\n", g->type, sd, static_cast<double>(q[0]), static_cast<double>(q[1]), static_cast<double>(q[2]));
            }
        }
        for (int guard = 0; node && node != list && guard < 64; ++guard, node = ps2::ld32(node), ++flares) {
            const int type = ps2::ld8(node + 0xDu);
            const float y = std::bit_cast<float>(ps2::ld32(node + 0x34u));
            if (own_kind(node)) {  // (his fog / semi lights, the file taken away since)
                ps2::st8(node + 0xCu, 0);
                continue;
            }
            if (type == 0 && g_popup >= 0.0f) {  // (pop-ups: no head lamp light while the pods move; on once they are up)
                if (g_popup < 1.0f) ps2::st8(node + 0xCu, 0);
                else if (g_lamps >= 0 && (g_lamps & 1)) ps2::st8(node + 0xCu, 1);
            }
            // (the lead 2026-11-27, the 911 GT3 at night: "the light source placement is wrong"; the helper's RS 6 / V8 Vantage
            // finding of 2026-11-26, its fix 480c9f6) the head lamps as the tails since 2026-11-22: the lamp table lists every
            // front lamp (the 911 GT3 3 a side: two in the unit, one in the bumper at 0.49 m up; the RS 6 main, fog, corner) and
            // the flares were handed out in its order, so the second and third a side went to the bumper / fog / corner lamps.
            // Now one head glow (type 0) a side at the middle of the parts that light up with the headlights (role 3: the front
            // lenses, GT4's night-branch front parts or the front lit / unlit twins), the side's other head glows off, the beams
            // (types 7 / 8) from there too; every GT body (a GT3 body and the older files too, not only the pass-list ones).
            // NFS_GT_HEAD_TABLE=1: the table (before)
            if ((type == 0 || type == 7 || type == 8) && !head_table()) {
                const int sd = y >= 0 ? 1 : 0;
                if (head[sd].n || main_at[sd].n) {
                    // (no head lamp parts - a GT3 body: the main head lamps' middle, main_heads, fitted as the table's)
                    // (the lead's F9s 2026-12-13, the car select: the XJ220's glints on the bonnet beside its pods, the Clio's
                    // between its head and fog lamps, "the rest of the cars that lined up ... was a fluke") the lit parts' middle
                    // is every night-branch front part's - the Clio's fog lamps with its head lamps (1.713, 0.587, 0.445 for
                    // lamps at 0.52 and 0.21 up), the XJ220's low front lamps with its pods' (1.927, 0.60, 0.52 for a pod lamp at
                    // 1.808, 0.74, 0.474). So where the car has GT4's lamp table: its main head lamps' middle (the side's head
                    // lamps within 15 cm of its highest - the Clio's twin lamps are 11 cm apart, the 911 GT3's bumper lamp 18 cm
                    // away), the parts' middle only without a table (the E 55, the lead's). NFS_GT_HEAD_PARTS=1: the parts first
                    static const bool parts_first = std::getenv("NFS_GT_HEAD_PARTS") != nullptr;
                    const Acc &ma = main_at[sd];
                    const bool by_parts = head[sd].n && (parts_first || !ma.n);
                    // (the lead 2026-12-13: "twins and triples are twins and triples for a reason, they are individual lights")
                    // a head glow at EACH main head lamp of the table - the Vantage's three a side, the Clio's / SL 55's / W12's
                    // two (add_lamp_flares makes the flares the NFS car lacks); the beams (7 / 8) stay one a side, from their
                    // middle. NFS_GT_HEAD_ONE=1: one glow a side at the middle (10:40 - 11:00 of that day)
                    static const bool head_one = std::getenv("NFS_GT_HEAD_ONE") != nullptr;
                    if (type == 0 && (by_parts || head_one)) {  // (one head glow a side, the side's others off)
                        if (head_used[sd]) {
                            ps2::st8(node + 0xCu, 0);
                            continue;
                        }
                        head_used[sd] = true;
                    }
                    if (type == 0 && !by_parts && !head_one) {
                        if (main_given[sd] >= main_pts[sd].size()) {
                            ps2::st8(node + 0xCu, 0);
                            continue;
                        }
                        const std::array<float, 3> &q = main_pts[sd][main_given[sd]++];
                        if (g_popup < 0.0f) ps2::st8(node + 0xCu, 1);  // (one we switched off before; pop-ups: set above)
                        for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(node + 0x30u + 4u * k, std::bit_cast<std::uint32_t>(q[k]));
                        continue;
                    }
                    const std::array<float, 3> q = by_parts ? mid(head[sd]) : std::array<float, 3>{ma.s[0] / ma.n, ma.s[1] / ma.n, ma.s[2] / ma.n};
                    for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(node + 0x30u + 4u * k, std::bit_cast<std::uint32_t>(q[k]));
                    continue;
                }
            }
            if (type == 7 || type == 8) {  // HEADLIGHT_RIGHT / _LEFT, NFS's main headlight flares: the nearest GT4 head lamp on its side
                const float x = std::bit_cast<float>(ps2::ld32(node + 0x30u)), z = std::bit_cast<float>(ps2::ld32(node + 0x38u));
                const std::array<float, 3> *to = nullptr;
                float best = 1e9f;
                for (const auto &[k, q] : at)
                    if (k == 1 && (q[1] >= 0) == (y >= 0)) {
                        const float d = (q[0] - x) * (q[0] - x) + (q[1] - y) * (q[1] - y) + (q[2] - z) * (q[2] - z);
                        if (d < best) best = d, to = &q;
                    }
                if (to)
                    for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(node + 0x30u + 4u * k, std::bit_cast<std::uint32_t>((*to)[k]));
                continue;
            }
            if (type != 0 && type != 1 && type != 2) continue;
            const bool centre = type != 0 && std::fabs(y) < 0.15f;
            // (a GT3 body, the 911 GT3: its lamp table is GT3's own GTCI lamp records - exact; its lit lens a strip across both
            // lamps, whose halves' middles missed them) the table
            // (the GT90, 139: its lamps.txt is exact, and one of its lit parts holds the third brake light on the roof with the tail lamps - the middle fell in the cabin;
            // the lead 2026-12-16: the front glints line up, the rear ones don't)
            if (type != 0 && !tail_table && g->body.gtcar && g->type != 139) {
                const int sd = y >= 0 ? 1 : 0;
                const Acc &brk = centre ? (lit_centre.n ? lit_centre : centre_acc) : (lit[sd].n ? lit[sd] : brake[sd]);
                const Acc &ambient = centre ? amb_centre : amb[sd];
                const Acc &a = !braking_now && ambient.n ? ambient : brk;
                if (a.n && (centre || type == 2 || !tail_used[sd])) {
                    if (!centre && type == 1) tail_used[sd] = true;
                    const std::array<float, 3> q = mid(a);
                    for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(node + 0x30u + 4u * k, std::bit_cast<std::uint32_t>(q[k]));
                    continue;
                }
                if (a.n || centre) {  // (a second brake flare on a side, or no centre lamp: off)
                    ps2::st8(node + 0xCu, 0);
                    continue;
                }
            }
            // the flare types as CarRenderInfo::Render lights them (its Force*On switches: ForceHeadlightsOn -> type 0,
            // ForceBrakelightsOn -> type 1, ForceReverselightsOn -> type 2): type 1 the brake lamps (two sides and the centre
            // third brake light) to GT4's brake lamps; type 2 the reverse lamps - GT4 lists none - to its tail lamps (mid lamp)
            const int want = type == 0 ? 1 : type == 1 ? 3 : 2;
            const int side = y >= 0 ? 1 : 0;
            const std::array<float, 3> *to = nullptr;
            int seen = 0;
            for (const auto &[k, q] : at) {
                if (k != want) continue;
                const bool lamp_centre = std::fabs(q[1]) < 0.15f;
                if (centre != lamp_centre || (!centre && (q[1] >= 0 ? 1 : 0) != side)) continue;
                if (centre || seen++ == given[side][want]) { to = &q; break; }
            }
            if (!to) {
                if (centre) ps2::st8(node + 0xCu, 0);  // (no centre lamp on this car)
                continue;
            }
            if (!centre) ++given[side][want];
            for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(node + 0x30u + 4u * k, std::bit_cast<std::uint32_t>((*to)[k]));
        }
        if (static int told = 0; told < 24 && g->told_lamps_table != g->type) {
            ++told;
            g->told_lamps_table = g->type;
            int n[5] = {0, 0, 0, 0, 0};
            for (const auto &[k, q] : at) ++n[k];
            std::fprintf(stderr, "[gt3] car %d's light sources at GT4's lamps: %d NFS flares; GT4 has %d head, %d tail, %d brake lamps; given out head %d + %d, brake %d + %d\n",
                         g->type, flares, n[1], n[2], n[3], given[0][1], given[1][1], given[0][3], given[1][3]);
        }
        return;
    }
    for (int guard = 0; node && node != list && guard < 64; ++guard, node = ps2::ld32(node)) {
        const int type = ps2::ld8(node + 0xDu);
        const float y = std::bit_cast<float>(ps2::ld32(node + 0x34u));
        if (static int told_types = 0; std::getenv("NFS_GT_LAMP_LOG") && told_types++ < 40)
            std::fprintf(stderr, "[gt3] car %d flare: type %d enabled %d at (%.2f, %.2f, %.2f)\n", g->type, type, ps2::ld8(node + 0xCu),
                         std::bit_cast<float>(ps2::ld32(node + 0x30u)), y, std::bit_cast<float>(ps2::ld32(node + 0x38u)));
        const Acc *to = nullptr;
        if (type == 0 && g_popup >= 0.0f) {  // (pop-ups: no head lamp light while the pods move; on once they are up)
            if (g_popup < 1.0f) ps2::st8(node + 0xCu, 0);
            else if (g_lamps >= 0 && (g_lamps & 1)) ps2::st8(node + 0xCu, 1);
        }
        if (type == 0) to = &head[y >= 0 ? 1 : 0];
        else if (type == 1 || type == 2) to = &brake[y >= 0 ? 1 : 0];
        else continue;
        if (type != 0 && std::fabs(y) < 0.15f) {  // a centre flare (a third brake light): the body's centre lamp, or off
            if (!centre.n) {
                ps2::st8(node + 0xCu, 0);
                continue;
            }
            to = &centre;
        }
        if (!to->n) continue;  // (nothing of ours for it: where NFS put it)
        // (the lead's R1 2026-11-22 20:54: the E 55's brake light sources "off and higher") the parts' middle where the body is
        // drawn: lowered (body_lower) and raked (body_pitch about pitch_x), as the lamp table's points above - the mesh is not
        // (the centre one sat on the rear window, the side ones above their lamps); the lit parts' middle (role 4) where the
        // car has them, as above
        if (type != 0) {
            const int sd = y >= 0 ? 1 : 0;
            const bool c_ = to == &centre;
            if (!braking_now && (c_ ? amb_centre.n : amb[sd].n)) to = c_ ? &amb_centre : &amb[sd];
            else if (c_ ? lit_centre.n : lit[sd].n) to = c_ ? &lit_centre : &lit[sd];
        }
        float p[3];
        for (int k = 0; k < 3; ++k) p[k] = to->s[k] / static_cast<float>(to->n);
        {
            const float rc = native::exact::cos(g->body_pitch), rs = native::exact::sin(g->body_pitch), x = p[0], z = p[2];
            p[0] = rc * x + rs * z + g->pitch_x * (1 - rc);
            p[2] = -rs * x + rc * z + rs * g->pitch_x - g->body_lower;
        }
        if (static int told = 0; told++ < 12)
            std::fprintf(stderr, "[gt3] car %d flare type %d at (%.2f, %.2f, %.2f) -> its lamp (%.2f, %.2f, %.2f)\n", g->type, type,
                         std::bit_cast<float>(ps2::ld32(node + 0x30u)), y, std::bit_cast<float>(ps2::ld32(node + 0x38u)), p[0], p[1], p[2]);
        for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(node + 0x30u + 4u * k, std::bit_cast<std::uint32_t>(p[k]));
    }
}

// (M-101, CAR_RENDERER_DESIGN.md) NFS_GT_NATIVE=1: the GT cars' parts shaded natively (step C0: their own lighting and
// reflection weight; the rest of the design to come)
bool cull_test() {  // NFS_GT_CULL=1: GT parts' back faces culled by their normals (a test: GT4 itself does not cull)
    static const bool on = [] { const char *e = std::getenv("NFS_GT_CULL"); return e && *e == '1'; }();
    return on;
}
// ON by default (the lead, 2026-11-20: the GT cars' own pass lists are the imported cars, and their ray tracing - the GT
// reflection layers and base / colour passes traced - needs them); NFS_GT_NATIVE=0 the old bodies (<id>_body.gt3m)
bool native_on() {
    static const bool on = [] { const char *e = std::getenv("NFS_GT_NATIVE"); return !(e && *e == '0'); }();
    return on;
}

bool put_in(ModelJob &job, const std::vector<Prim> &prims, const std::vector<TextureRef> &textures, const MeshRef &mesh,
            std::vector<std::pair<std::vector<int>, MeshRef>> &shifted, bool wheel) {
    const bool glass_fallback = !wheel;
    int best = -1, blended = -1;
    std::size_t best_tris = 0;
    std::vector<std::size_t> sorted;  // the job's alpha-sorted strips (drawn, no group: the NFS car's glass)
    const SolidMesh *nfs = job.mesh.get();
    for (std::size_t i = 0; i < job.strips.size(); ++i) {
        const ModelJob::Strip &s = job.strips[i];
        if (!s.drawn) continue;
        if (s.group < 0) {
            sorted.push_back(i);
            continue;
        }
        if (job.groups[static_cast<std::size_t>(s.group)].blend) {
            if (blended < 0) blended = static_cast<int>(i);
            continue;
        }
        std::size_t tris = 1;
        if (nfs)
            for (const StripMesh &m : nfs->strips)
                if (m.entry == static_cast<int>(i)) tris += m.indices.size() / 3;
        // (H90, the lead: "the S15 Silvia and S2000 have no reflections": on the Z8 / Viper the biggest opaque strip is not the
        // paint, it has no env pass) roster imports: a lit strip with the env pass counts first
        if (!wheel && g->rim_911 && (s.flags & 0x100u) && s.material >= 0) tris += 1u << 24;
        if (best < 0 || tris > best_tris) best = static_cast<int>(i), best_tris = tris;
    }
    // (the lead, 2026-11-10: "the headlights look flat compared to Gran Turismo and have no reflections, like the windows")
    // the GT3 body's blended parts (windows, lamp lenses) are drawn in the NFS car's own glass draws: each takes one of
    // its alpha-sorted strips (their blending, sort key, VU1 flags with the env pass) with its own texture; more blended
    // parts than NFS glass strips: the rest with the body as before. A pass of glass only (the front end's CarRenderInfo
    // flags 8) draws just those.
    const bool glass_only = best < 0;
    if (glass_only && (wheel || sorted.empty())) return false;
    // the glass strips this solid has, kept per strip count (a LOD): a strip culled this frame is not in the job's list,
    // and a mesh per set of visible glass strips made a new mesh (a GPU upload) whenever the camera moved (the lead's run
    // 2026-11-10: slowdowns at boot and in dust); now the set only grows, one mesh per LOD in practice
    if (!wheel) {
        static std::vector<std::pair<std::size_t, std::vector<std::size_t>>> known;  // (per car: its type x 4096 + the strip count)
        const std::size_t key = static_cast<std::size_t>(g->type) * 4096u + job.strips.size();
        auto k = std::find_if(known.begin(), known.end(), [&](const auto &e) { return e.first == key; });
        if (k == known.end()) known.emplace_back(key, sorted), k = known.end() - 1;
        else
            for (const std::size_t i : sorted)
                if (std::find(k->second.begin(), k->second.end(), i) == k->second.end()) k->second.push_back(i), std::sort(k->second.begin(), k->second.end());
        sorted = k->second;
    }
    const ModelJob::Strip opaque = glass_only ? job.strips[sorted[0]] : job.strips[static_cast<std::size_t>(best)];
    const ModelJob::Strip glass = blended >= 0 ? job.strips[static_cast<std::size_t>(blended)] : opaque;
    if (!wheel && g->rim_911) {  // (H90: the S15's body without reflections) which NFS strip the body is drawn like, once per car and LOD
        static std::vector<std::pair<std::int32_t, std::size_t>> told;
        const auto key = std::make_pair(g->type, job.strips.size());
        if (std::find(told.begin(), told.end(), key) == told.end() && told.size() < 256) {
            told.push_back(key);
            int env_strips = 0;
            for (const ModelJob::Strip &s : job.strips) env_strips += s.drawn && (s.flags & 0x100u) ? 1 : 0;
            std::fprintf(stderr, "[gt3] car %d's body drawn like NFS strip %d of %zu: VU1 flags 0x%X (env pass %s), material %d, group %d (%s); %d NFS strips have the env pass\n",
                         g->type, best, job.strips.size(), opaque.flags, (opaque.flags & 0x100u) ? "on" : "off", opaque.material, opaque.group,
                         opaque.group >= 0 && job.groups[static_cast<std::size_t>(opaque.group)].env ? "the group has env" : "no env in the group", env_strips);
        }
    }
    for (ModelJob::Strip &s : job.strips) s.texture = nullptr;
    job.own_strips_hidden = true;
    const std::size_t base = job.strips.size();
    int gt_material = -1;  // (M-101 C0: this job's GT material, made at its first native part)
    static const std::vector<std::pair<int, int>> hidden = [] {  // NFS_GT_HIDE_PARTS=a-b[,c-d...]: parts not drawn (debugging)
        std::vector<std::pair<int, int>> v;
        const char *e = std::getenv("NFS_GT_HIDE_PARTS");
        for (const char *q = e; q && *q;) {
            int a = std::atoi(q), b = a;
            while (*q && *q != '-' && *q != ',') ++q;
            if (*q == '-') b = std::atoi(++q);
            while (*q && *q != ',') ++q;
            if (*q == ',') ++q;
            v.emplace_back(a, b);
        }
        return v;
    }();
    if (!wheel && !prims.empty() && prims[0].gt_pass >= 0) {
        // (M-101 C2, CAR_RENDERER_DESIGN.md) the GT model's own pass list: every part in its order, in the opaque group the
        // NFS body draws in (its place in NFS's frame: depth, order, view), each with its pass and GS state (build_job
        // draws them a run of one pass at a time), its own material rows, GT's lighting (flag 0x800000); a callback branch
        // drawn when NFS's state picks it: by day, tail lamps by the brake lights
        if (glass_only) return false;  // (the front end's glass pass: the car drawn whole in its main pass)
        static const TextureRef white = [] { const std::vector<std::uint8_t> px = {255, 255, 255, 0x80}; return TextureRef(texture_from(px, 0, 1, 1)); }();
        const bool braking = g_lamps >= 0 && (g_lamps & 2);
        std::vector<int> ents;
        const PopupGeo *pop = g_popup >= 0.0f ? &popup_geo(*mesh, prims) : nullptr;
        const int pose = pop ? static_cast<int>(std::lround(g_popup * kPopupSteps)) : kPopupSteps;
        job.strips.reserve(job.strips.size() + prims.size()), job.materials.reserve(job.materials.size() + prims.size()), ents.reserve(prims.size() + 1);
        for (std::size_t pi = 0; pi < prims.size(); ++pi) {
            const Prim &p = prims[pi];
            ModelJob::Strip s = opaque;
            bool drawn = true;
            // (the lead 2026-11-18: "Start headlights now") GT4's time-of-day callback 7: branch 1 (night) holds the LIT headlight
            // units (E 55 0.28, Supra 0.41, Saleen 0.13, Ford 0.21 / 0.22: bright lamp art; the Cizeta's, ZR-1's, RX-7's pop-ups
            // raised) and its own tail lamp twins, branch 0 (day) the unlit ones: night drawn while NFS has the car's headlights
            // on, day otherwise (NFS_GT_NIGHT=0: always day, as before)
            static const bool night_on = [] { const char *e = std::getenv("NFS_GT_NIGHT"); return !(e && *e == '0'); }();
            // (the lead 2026-11-18: "when using horn, only the headlights should come on not the taillights") the night parts at
            // the back (its lit tail lamps) only while the lights are on by default - the evening / night races (the track's
            // setting, as CarRenderInfo::UpdateLightStateTextures reads it) and the car select; a horn flash: the front's only
            const bool night = night_on && g_lamps >= 0 && (g_lamps & 1) && (front_part(*mesh, pi) || g_tail_lit);
            if ((p.gt_branch & 2) && !(p.gt_branch & 1) && !night) drawn = false;
            if ((p.gt_branch & 1) && !(p.gt_branch & 2) && night) drawn = false;
            if (pop && pi < pop->kind.size() && pop->kind[pi]) {  // (pop-ups) the pods while not down, the closed lids while down
                // (the lead 2026-11-18, after trying the lid as the pods' bottom and a dark cap: "revert it back to how we first
                // implemented it") the pods while not down, the closed lids while down
                // (2026-11-18 later: the lid turns with the pod as its top / back - hidden once fully up: under GT4's open bonnet
                // hole it would show)
                drawn = pop->kind[pi] == 3 ? (pop->lid_turns ? pose < kPopupSteps : pose == 0) : pose > 0;
                for (const auto &[a, b] : hidden) drawn = drawn && !(static_cast<int>(pi) >= a && static_cast<int>(pi) <= b);
            }
            if ((p.gt_branch & 4) && braking) drawn = false;
            if ((p.gt_branch & 8) && !braking) drawn = false;
            if (p.gt_branch & (16 | 32)) {  // (H160) a lamp of one side: whole or broken
                const int at = ((p.gt_branch & (4 | 8 | 128)) ? 2 : 0) + ((p.gt_branch & 32) ? 1 : 0);
                const bool broken = (g_broken >> at & 1) != 0;
                if (broken != ((p.gt_branch & (64 | 128)) != 0)) drawn = false;
            }
            for (const auto &[a, b] : hidden) drawn = drawn && !(static_cast<int>(pi) >= a && static_cast<int>(pi) <= b);  // (NFS_GT_HIDE_PARTS)
            s.texture = !drawn ? TextureRef{} : p.gt_pass == 3 ? white : p.dim && g_tail_lit ? p.dim : p.texture >= 0 && p.texture < static_cast<int>(textures.size()) ? textures[static_cast<std::size_t>(p.texture)] : white;
            s.gt_pass = static_cast<std::int8_t>(p.gt_pass), s.gt_state = static_cast<std::uint8_t>(p.gt_state);
            auto &q = job.materials.emplace_back();
            std::memcpy(q.data(), p.gt_rows.data(), sizeof q);
            static const bool chrome = [] { const char *e = std::getenv("NFS_GT_CHROME"); return e && *e == '1'; }();
            if (chrome) q[7] = std::bit_cast<std::uint32_t>(1.0f), q[15] = 0;
            // NFS_GT_REFLECT=<scale> (the lead 2026-11-18, the Speedster's paint "a little too reflective?"): every reflection
            // layer's weight (C0, C1) scaled - GT4's reflectivity was set for GT4's own dim reflection picture, NFS's is brighter
            static const float reflect = [] { const char *e = std::getenv("NFS_GT_REFLECT"); return e ? std::strtof(e, nullptr) : 1.0f; }();
            if (p.gt_pass == 3 && reflect != 1.0f && !chrome) {
                q[7] = std::bit_cast<std::uint32_t>(std::bit_cast<float>(q[7]) * reflect);
                q[15] = std::bit_cast<std::uint32_t>(std::bit_cast<float>(q[15]) * reflect);
            }
            s.material = static_cast<std::int16_t>(job.materials.size() - 1);
            s.flags = 0x800000u | 0x80u | (p.gt_pass == 3 ? 0x100u : 0u) | ((p.gt_state & 1u) && !(p.gt_state & 8u) ? 0x2000000u : 0u) | (p.gt_state & 32u ? 0x10000000u : 0u) | (chrome ? 0x4000000u : 0u) | (cull_test() ? 0x8000000u : 0u);
            ents.push_back(static_cast<int>(job.strips.size()));
            job.strips.push_back(s);
        }
        int scuff_entry = -1;
        if (g_hit && g_scratches) {  // (H160) the scratches over the paint, after everything (colour only, blended by their alpha)
            ModelJob::Strip s = opaque;
            s.texture = g_scratches, s.gt_pass = 1, s.gt_state = 2;
            auto &q = job.materials.emplace_back();
            const float rows[16] = {1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 24, 0, 0, 0, 0};
            std::memcpy(q.data(), rows, sizeof rows);
            s.material = static_cast<std::int16_t>(job.materials.size() - 1), s.flags = 0x800000u | 0x80u;
            scuff_entry = static_cast<int>(job.strips.size());
            ents.push_back(scuff_entry);
            job.strips.push_back(s);
        }
        if (g_hit)  // (the zones' amounts, 7 an int: a mesh each)
            for (std::size_t k = 0; k < 32; k += 7) {
                int pack = 0;
                for (std::size_t i = k; i < std::min<std::size_t>(32, k + 7); ++i) pack = pack << 4 | g_hits[i];
                ents.push_back(-1000000 - pack);
            }
        const bool posed = pop && pose > 0 && pose < kPopupSteps;  // (the pods and lids turned; fully up: GT4's own)
        if (posed) ents.push_back(-1 - pose);  // (the pods' pose: its own mesh, cached with the strip list)
        auto it = std::find_if(shifted.begin(), shifted.end(), [&](const auto &e) { return e.first == ents; });
        if (it == shifted.end()) {
            if (shifted.size() >= 48) shifted.erase(shifted.begin());
            auto m = std::make_shared<SolidMesh>(*mesh);
            m->gpu = nullptr;
            for (std::size_t k = 0; k < m->strips.size() && k < ents.size(); ++k) m->strips[k].entry = ents[k];
            if (g_hit) dent(*m, prims, scuff_entry);
            if (posed)  // the pods turned toward closed: (1 - pose) of the way
                for (std::size_t k = 0; k < m->strips.size() && k < pop->kind.size(); ++k) {
                    if (pop->kind[k] != 1 && !(pop->kind[k] == 3 && pop->lid_turns)) continue;
                    std::vector<int> tri_group;  // (by triangle: each its own vertices, turned with its pod)
                    if (pop->by_triangle()) {  // (cut at the split: each piece turned with its own lamp)
                        StripMesh &st = m->strips[k];
                        std::vector<Vertex> vs;
                        const bool panel = k < pop->panel.size() && pop->panel[k];
                        pop->cut(st, vs, pop->kind[k] == 1 && !panel, panel);
                        if (vs.size() > 65535) vs.resize(65535 / 3 * 3);
                        std::vector<std::uint16_t> is(vs.size());
                        for (std::size_t q = 0; q < vs.size(); ++q) is[q] = static_cast<std::uint16_t>(q);
                        for (std::size_t q = 0; q + 2 < vs.size(); q += 3) {
                            const int gi = pop->group(vs[q], vs[q + 1], vs[q + 2], pop->kind[k] == 1 && !panel);
                            tri_group.insert(tri_group.end(), {gi, gi, gi});
                        }
                        st.vertices = std::move(vs), st.indices = std::move(is);
                    }
                    m->strips[k].front = -1;  // (its vertices move)
                    for (std::size_t vi = 0; vi < m->strips[k].vertices.size(); ++vi) {
                        Vertex &v = m->strips[k].vertices[vi];
                        const PopupSide &sd = pop->side[pop->by_triangle() ? tri_group[vi] : pop->group(v)];
                        if (!sd.ok || v.z < pop->floor) continue;
                        // a pod (1 - up) of the closing turn back; its lid (in its closed place) up of the opening turn
                        const float up = static_cast<float>(pose) / kPopupSteps;
                        const float a = pop->kind[k] == 1 ? sd.angle * (1.0f - up) : -sd.angle * up;
                        turn(sd.hx, sd.hz, a, v.x, v.z);
                        float nx = v.nx, nz = v.nz;
                        turn(0, 0, a, nx, nz);
                        v.nx = static_cast<std::int8_t>(std::clamp(std::lround(nx), -127L, 127L)), v.nz = static_cast<std::int8_t>(std::clamp(std::lround(nz), -127L, 127L));
                    }
                }
            native::upload_ahead(m, nullptr);
            shifted.emplace_back(ents, std::move(m));
            it = shifted.end() - 1;
        }
        job.mesh = it->second;
        return true;
    }
    // untextured primitives (the wheels' tyre walls, the only ones): rubber, the GT3 tyre texture's mean colour (37, 37, 40)
    // under their vertex colour (0d: white made them light grey, the lead saw "chrome")
    static const TextureRef rubber = [] { const std::vector<std::uint8_t> px = {37, 37, 40, 0x80}; return TextureRef(texture_from(px, 0, 1, 1)); }();
    std::vector<int> entries;  // each primitive's strip in the job
    std::size_t next_glass = 0;
    // (NFS_GT_HIDE_PARTS, a debug switch: `hidden` above - the body's parts numbered so not drawn, to find which part a look
    // comes from: the lead's R1 18:34, a silver panel on the 190 E that no reflection setting changed)
    for (std::size_t pi = 0; pi < prims.size(); ++pi) {
        const Prim &p = prims[pi];
        bool hide = false;
        for (const auto &[a, b] : hidden) hide = hide || (!wheel && static_cast<int>(pi) >= a && static_cast<int>(pi) <= b);
        // NFS_GT_NOENV_PARTS=a-b (with it): those parts without the env (reflection) pass
        static const std::pair<int, int> noenv = [] {
            const char *e = std::getenv("NFS_GT_NOENV_PARTS");
            int a = -1, b = -1;
            if (e && std::sscanf(e, "%d-%d", &a, &b) < 2) b = a;
            return std::pair<int, int>{a, b};
        }();
        const bool no_env_here = !wheel && static_cast<int>(pi) >= noenv.first && static_cast<int>(pi) <= noenv.second;
        const TextureRef tex = hide ? TextureRef{} : p.texture >= 0 && p.texture < static_cast<int>(textures.size()) ? textures[static_cast<std::size_t>(p.texture)] : rubber;
        if (!wheel && p.mode == 2 && next_glass < sorted.size()) {
            const std::size_t at = sorted[next_glass++];
            job.strips[at].texture = tex;
            if (static const bool log = std::getenv("NFS_GT_PARTS_LOG") != nullptr; log)  // (debugging) a glass part's NFS strip
                if (static int told = 0; told++ < 80)
                    std::fprintf(stderr, "[gt3] car %d glass part %zu: texture %d role %d in NFS glass strip %zu (flags 0x%X)\n", g->type, pi, p.texture, p.role, at,
                                 job.strips[at].flags);
            // its alpha sort key from its own place (the middle of its box in the fitted body), not the NFS glass strip's
            // whose slot it takes (the lead, 2026-11-10: glass seen through other glass drew wrong: the rear window keyed at
            // the NFS windscreen's depth). Not the Porsche (the lead: "leave the Porsche GT3 alone"): its glass as it was
            if (g->type != kGt3 && pi < mesh->strips.size() && !mesh->strips[pi].vertices.empty()) {
                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
                for (const Vertex &v : mesh->strips[pi].vertices) {
                    const float q[3] = {v.x, v.y, v.z};
                    for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], q[k]), hi[k] = std::max(hi[k], q[k]);
                }
                job.strips[at].own_sort_point = true;
                for (int k = 0; k < 3; ++k) job.strips[at].sort_point[k] = (lo[k] + hi[k]) * 0.5f;
            }
            // (the lead: the GT4 cars' rear windows a white glare) a GT4 body's window: a fixed reflection (fs_env flag 0x80000), not
            // the gloss of its texture's alpha (its see-through amount)
            if (g->nose > 0) job.strips[at].flags |= 0x80000u;
            if (p.role == 3) job.strips[at].flags &= ~(0x80000u | 0x40000u | 0x100u | 0x4u);  // (a head lamp's glass: below)
            // (the lead 2026-11-27, the 911 GT3 at night: "the headlights have like a black surround") a GT3 body's head lamp
            // glass (no roles: head_unit finds it, its parts 64 / 65) took the windscreen's strip with its reflection pass - at
            // night a dark navy sheet over the lamp: GT3 paints the unit's chrome housing in this glass's texture (lit by the
            // night's dark light), its chrome its reflection. With the headlights on: lit (0x200000), the reflection kept (the
            // lead 2026-11-27 on its darks lifted toward grey instead: "why is it grey now? it looks painted still"); the
            // reflections at night lit by the street lamps (gpu_renderer.cpp rt_trace, rt_hit_lamps)
            else if (g_lamps >= 0 && (g_lamps & 1) && head_unit(*mesh, prims, pi, g->body.lamps, g->fit))
                job.strips[at].flags |= 0x200000u;
            entries.push_back(static_cast<int>(at));
            continue;
        }
        if (!wheel && p.mode == 2 && !sorted.empty() && g->type != kGt3) {
            // (the lead: glass behind glass) a glass part past the NFS glass strips: a sorted draw of its own, like the first
            // NFS glass strip (its blending and list), at its own place (compose.cpp adds it to the sorted draws)
            ModelJob::Strip s = job.strips[sorted[0]];
            s.texture = tex;
            s.sorted_like = static_cast<int>(sorted[0]);
            if (g->nose > 0) s.flags |= 0x80000u;  // (a GT4 window's fixed reflection, as above)
            // (M-100) a head lamp's glass (role 3, obj_to_gt3m: the lens texels over the lamp unit): its own texture blended, not
            // the windscreen's sky reflection / env pass (they made it a blue sheet that hid the unit)
            if (p.role == 3) s.flags &= ~(0x80000u | 0x40000u | 0x100u | 0x4u);
            if (pi < mesh->strips.size() && !mesh->strips[pi].vertices.empty()) {
                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
                for (const Vertex &v : mesh->strips[pi].vertices) {
                    const float q[3] = {v.x, v.y, v.z};
                    for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], q[k]), hi[k] = std::max(hi[k], q[k]);
                }
                s.own_sort_point = true;
                for (int k = 0; k < 3; ++k) s.sort_point[k] = (lo[k] + hi[k]) * 0.5f;
            }
            entries.push_back(static_cast<int>(job.strips.size()));
            job.strips.push_back(s);
            continue;
        }
        ModelJob::Strip s = p.mode == 2 ? glass : opaque;
        s.texture = glass_only ? nullptr : tex;
        // (0d) the tyre (the wheels' opaque parts: tread and sidewalls): no env map (reflection) pass; (the lead, 2026-11-10:
        // "the sidewall is too reflective, as black as the tread") and unlit: VU1 flags 0, no light material (the NFS tyre
        // strip's specular lit the flat sidewall), so both are the rubber colour under their vertex colour
        if (wheel && p.mode == 0) s.flags = 0, s.material = -1;
        // (H86, the lead: "the back part of the car is still silver when selecting purple", the Zonda's own tail) the GT3
        // body's dark parts (the tail's mesh panel, grilles, under-trim: textures of mean brightness under 40 of 255) get no
        // NFS env (reflection) pass: the paint's strong reflection, which does not take the paint, made them silver on any
        // paint. Not the Porsche (the lead: leave it alone): its look as it was
        // (H90, the R34 in Bay Side Blue / Black Pearl "has no reflections") for cars with rim_911 (the roster imports) a
        // painted panel (a texture some paint replaces) keeps the pass whatever its colour, the rest judged by paint 0's texel
        bool paint_panel = false;
        if (!wheel && g->rim_911)
            for (const auto &list : g->body.paints)
                if (p.texture >= 0 && static_cast<std::size_t>(p.texture) < list.size() && static_cast<std::size_t>(p.texture) < g->body.textures.size() &&
                    list[static_cast<std::size_t>(p.texture)] != g->body.textures[static_cast<std::size_t>(p.texture)])
                    paint_panel = true;
        // (H108, the lead's R1s 2026-11-17: the 190 E's blue-black body without reflections, its grille's black and its logos
        // reflecting as squares) a GT4 body (nose +1) whose file marks its paint (role 1, gt4_import.py): the env pass on the
        // paint only, whatever its darkness; every other part (logos, grille, trim, lamps: cut-out parts reflected over
        // their transparent texels) without it
        const bool gt4_roles = !wheel && g->nose > 0 && std::any_of(prims.begin(), prims.end(), [](const Prim &q) { return q.role == 1; });
        if (gt4_roles && p.mode != 2) {
            // (M-100: role 7, a lamp reflector - GT4 makes its dark texture chrome with its reflection: the env pass by its
            // alpha like the paint's)
            // Role 3, a head lamp's lens / cover: GT4 adds its reflection on it by the reflector's alpha under it (ColorMask keeps
            // the reflector's): the env pass at its own alpha's full strength (opaque cover texels: full)
            // (role 8: a head lamp's surround - its lens texture's body-coloured texels, obj_to_gt3m - painted like the body)
            if (p.role != 1 && p.role != 7 && p.role != 8 && !(p.role == 3 && !std::getenv("NFS_GT_LENS_NOENV"))) s.flags &= ~0x100u;
            // (the lead: the ZR-1's pop-up lamp lids missing) role 2: GT4's dark inner skin, its triangles facing in (obj_to_gt3m):
            // one-sided (flag 0x100000: the shaders drop its back faces) - from outside it covered what sits lower, the lids
            if (p.role == 2) s.flags |= 0x100000u;
            // (the lead's R1 18:25: the 190 E a mirror in the race) the paint's reflection by GT4's own mask, which the file
            // keeps in the paint texture's alpha (gt4_import.py: mostly 20-70 % on the 190): the env pass scales by it
            // (gpu_renderer.cpp fs_env, flag 0x40000; a gloss strip's, flag 4 - the Corvette's paint - takes it for its texture
            // alpha), not the NFS model car's full strength on every texel (a file from before keeps its paint alpha full: as it was)
            else if (s.flags & 0x100u) s.flags |= 0x40000u;

        } else if (!wheel && g->type != kGt3 && p.mode != 2 && !paint_panel) {
            const float b = brightness(g->rim_911 && p.texture >= 0 && static_cast<std::size_t>(p.texture) < g->body.textures.size() ? g->body.textures[static_cast<std::size_t>(p.texture)] : tex);
            if (b >= 0 && b < 40.0f) s.flags &= ~0x100u;
        }
        if (no_env_here) s.flags &= ~0x40104u;
        // (M-100) a lamp part lights up with NFS's lamp state: head lamps (role 3) with the headlights, tail lamps (roles 4, 6)
        // with the brake lights (shader flag 0x200000: brighter)
        // (a lit / unlit twin at the front - the Lotus Carlton's headlights - with the headlights: front_part)
        const bool twin_front = !wheel && (p.role == 4 || p.role == 5) && front_part(*mesh, pi);
        const int twin_bit = twin_front ? 1 : 2;
        // (2026-11-27) a head lamp unit's every part (head_unit: the reflector, projector and housing behind the lens) lit with
        // the headlights (self-lit under RT: rt_lit_lamp), its reflection as it has it (not its darks lifted to grey: "it
        // looks painted", the lead)
        if (!wheel && g_lamps >= 0 && (g_lamps & 1) && p.role != 3 && head_unit(*mesh, prims, pi, g->body.lamps, g->fit)) s.flags |= 0x200000u;
        if (!wheel && g_lamps >= 0 && ((p.role == 3 && (g_lamps & 1)) || (p.role == 6 && (g_lamps & 2)) || (p.role == 4 && (g_lamps & twin_bit)))) s.flags |= 0x200000u;
        // (the lead's GT4 R1s 2026-11-18, GT4's own Ford GT: its headlights light silver chrome units, ours dark grey - GT4 adds
        // its bright reflection picture on the dark cover texture) a head lamp's lens / cover with its dark texels lifted toward
        // light grey, the light ones (body-coloured rims, white) kept (shader flag 0x400000; NFS_GT_LENS_DIM=1: as its texture)
        if (!wheel && p.role == 3 && !std::getenv("NFS_GT_LENS_DIM")) s.flags |= 0x400000u;
        // (the lead 2026-11-18: "stop rendering the headlight lenses until we make the headlight reflectors work") a head lamp's
        // lens / cover not drawn (NFS_GT_LENSES=1: drawn, as above)
        if (static const bool lenses = std::getenv("NFS_GT_LENSES") != nullptr; !wheel && p.role == 3 && !lenses) s.texture = nullptr;
        // (M-100) GT4's lit / unlit lamp parts (roles 4 / 5): the one NFS's lamp state asks for (unknown: unlit)
        // (a car with only the lit twin at that end - its lamps hidden would leave black holes - draws it always)
        if (!wheel && (p.role == 4 || p.role == 5)) {
            const bool lit = g_lamps >= 0 && (g_lamps & twin_bit);
            bool has_unlit = false;
            for (std::size_t q = 0; q < prims.size(); ++q)
                if (prims[q].role == 5 && front_part(*mesh, q) == twin_front) has_unlit = true;
            if (has_unlit && (p.role == 4) != lit) s.texture = nullptr;
            // (M-100, the lead 2026-11-22) a GT3 body's lit brake lenses (scripts/gt3_brake_lenses.py: GT3's brake branch,
            // drawn over the unlit lamps) only while braking
            if (!has_unlit && !g->body.gtcar && !lit) s.texture = nullptr;
        }
        // (M-101 C0, CAR_RENDERER_DESIGN.md; NFS_GT_NATIVE=1) the GT part shaded the GT way, not by the NFS strip it is drawn
        // like: flag 0x800000 (gpu_renderer.cpp vs), its own material rows (GT's lighting under NFS's lights), its reflection
        // pass on the parts GT gives one (paint 1, reflectors 7, lamp surrounds 8) with GT3's weight 1 - 0.8 cos
        // (the lead 2026-11-18: "something made the GT3 cars lose their reflections") only a body whose file marks its parts
        // the GT4 import's way (gt4_roles: role 1 paint, 7 reflectors, 8 lamp surrounds) - GT3's converter sets no roles, and
        // this block took every GT3 part's reflection away; GT3 cars keep their own drawing until their pass list (C4)
        if (!wheel && native_on() && p.mode != 2 && gt4_roles) {
            // NFS_GT_CHROME=1 (the lead 2026-11-18: "the best reflections test, make it almost chrome"): every body part a
            // full mirror - GT's masks and the angle weight left out - to see every bump in its normals
            static const bool chrome = [] { const char *e = std::getenv("NFS_GT_CHROME"); return e && *e == '1'; }();
            if (gt_material < 0) {
                auto &q = job.materials.emplace_back();
                const float rows[16] = {0.8f, 0.8f, 0.8f, 0,  0.8f, 0.8f, 0.8f, 1.0f,  0.25f, 0.25f, 0.25f, 24,  0, 0, 0, 0.8f};  // (placeholders until C1 exports GT's own rows)
                std::memcpy(q.data(), rows, sizeof rows);
                if (chrome) q[7] = std::bit_cast<std::uint32_t>(1.0f), q[15] = 0;  // (weight 1 at every angle)
                gt_material = static_cast<int>(job.materials.size() - 1);
            }
            s.material = static_cast<std::int16_t>(gt_material);
            s.flags |= 0x800000u | 0x80u;
            if (chrome) s.flags &= ~(0x40000u | 0x4u);  // (no GT mask: full reflection)
            if (chrome || p.role == 1 || p.role == 7 || p.role == 8) {
                s.flags |= 0x100u;
                if (s.group >= 0) job.groups[static_cast<std::size_t>(s.group)].env = true;
            } else {
                s.flags &= ~0x100u;
            }
        }
        if (static const bool log = std::getenv("NFS_GT_PARTS_LOG") != nullptr; log && !wheel)
            if (static int told = 0; told++ < 400)
                std::fprintf(stderr, "[gt3] car %d part %zu: texture %d mode %d role %d flags 0x%X%s\n", g->type, pi, p.texture, p.mode, p.role, s.flags, hide ? " (hidden)" : "");
        if (p.mode == 2 && blended < 0 && !glass_fallback) s.texture = nullptr;
        entries.push_back(static_cast<int>(job.strips.size()));
        job.strips.push_back(s);
    }
    // a copy of the mesh with this job's strips (one per placement: each LOD's strip count and glass strips)
    auto it = std::find_if(shifted.begin(), shifted.end(), [&](const auto &e) { return e.first == entries; });
    if (it == shifted.end()) {
        if (shifted.size() >= 16) shifted.erase(shifted.begin());  // (a bound: the oldest placement goes)
        auto m = std::make_shared<SolidMesh>(*mesh);
        m->gpu = nullptr;
        for (std::size_t k = 0; k < m->strips.size() && k < entries.size(); ++k) m->strips[k].entry = entries[k];
        native::upload_ahead(m, nullptr);  // (H95) its GPU copy on the upload thread, before the render thread draws it
        shifted.emplace_back(entries, std::move(m));
        it = shifted.end() - 1;
    }
    job.mesh = it->second;
    return true;
}

// (the lead, 2026-11-10: "the tyres are still white ... switch to GT4's 3D rims", "don't use the GT3 tyre, the NFS tyre")
// The NFS tyre (the 911 Turbo's, 911TURBO_TIRE_*: tread and walls, and a flat square with a rim picture on its outer
// face) with Gran Turismo 4's BBS rim (wheel/menu/bbs_002w, scripts/obj_to_gt3m.py: NFS_GT4_RIM_FILE, default
// exports/po0001/gt4_bbs_002w.gt3m) in place of the flat rim picture:
//   - the tyre: the NFS solid's own strips (their textures, lighting), made NFS_GT3_WHEEL_SIZE (0.93) smaller about its
//     middle, as the GT3 wheels were; its flat rim face (the strips flat in y across the tyre's diameter) left out;
//   - the rim: GT4's unit rim (its axle the thinnest extent, the spoke face the end its hub sits at) scaled so its lip
//     meets the tyre's inner edge (NFS_GT4_RIM_FILL, default 1.0), its face where the flat face was (that end is outboard:
//     found from the rim picture, +y on the 911's tyre), the barrel inboard; drawn with the flat face's strip's draw group, VU1 flags and
//     material (NFS's rim lighting and reflection pass), GT4's own normals (smooth) and texture.
// NFS_GT4_RIM=0: the GT3 wheels (step 0c) instead.
// (H83 step B) GT4 rims by id ("bbs_002w": exports/po0001/gt4_<id>.gt3m, else exports/gt4/<id>.gt3m), loaded once each;
// car 67's own (its default when the Customize screen chose none) is NFS_GT4_RIM_FILE's, else bbs_002w
std::vector<std::unique_ptr<RimFile>> g_rim_files;
// (H95) a rim file read and made ready (any thread: the loader reads the cars' rims ahead)
std::unique_ptr<RimFile> read_rim(const std::string &id) {
    auto r = std::make_unique<RimFile>();
    r->id = id;
    const std::string exports = native::paths::exports();
    std::string path;
    if (id.empty()) {
        const char *e = std::getenv("NFS_GT4_RIM_FILE");
        path = e ? std::string(e) : exports + "po0001/gt4_bbs_002w.gt3m";
    } else {
        path = exports + "po0001/gt4_" + id + ".gt3m";
        if (!std::ifstream(path)) path = exports + "gt4/" + id + ".gt3m";
    }
    r->ok = load(r->body, path);
    Body &rim = r->body;
    // (2026-11-11, the road M3 GTR's bmw_0012w: the lead, "the rims have texture issue"; GT4's own render, his reference: a
    // plain bright silver) painted rims: NFS's chrome reflection pass (the Carrera GT tyre's, VU1 flag 0x100) put pink and
    // white flecks over its grey paint. NFS_GT4_RIM_ENV=1: every rim with it, as before
    static const char *const kMatteRims[] = {"bmw_0012w"};
    static const bool env_all = [] { const char *e = std::getenv("NFS_GT4_RIM_ENV"); return e && *e == '1'; }();
    for (const char *m : kMatteRims)
        if (!env_all && id == m) rim.matte = true;
    // GTPS2ModelTool writes a rim's reflection pass as a second material over the same vertices: drawn once
    // (the same positions and triangles: its UVs / normals may differ)
    const auto same_shape = [](const Prim &a, const Prim &b) {
        if (a.v.size() != b.v.size() || a.idx != b.idx) return false;
        for (std::size_t k = 0; k < a.v.size(); k += 12)
            for (int c = 0; c < 3; ++c)
                if (std::fabs(a.v[k + c] - b.v[k + c]) > 1e-4f) return false;
        return true;
    };
    for (std::size_t i = 1; i < rim.prims.size();)
        if (same_shape(rim.prims[i], rim.prims[i - 1])) rim.prims.erase(rim.prims.begin() + static_cast<std::ptrdiff_t>(i));
        else ++i;
    if (rim.prims.empty()) r->ok = false;
    std::fprintf(stderr, r->ok ? "[gt3] GT4's rim from %s: %zu parts\n" : "[gt3] no GT4 rim at %s (%zu parts)\n", path.c_str(), rim.prims.size());
    return r;
}
std::unique_ptr<RimFile> take_ready_rim(const std::string &id);  // below (the loader's)
const Body *rim_body(const std::string &id) {
    for (const auto &r : g_rim_files)
        if (r->id == id) return r->ok ? &r->body : nullptr;
    std::unique_ptr<RimFile> r = take_ready_rim(id);
    if (!r) r = read_rim(id);
    // (H95) its textures to the upload thread now
    if (r->ok)
        for (const TextureRef &t : r->body.textures) native::upload_ahead(nullptr, t);
    g_rim_files.push_back(std::move(r));
    return g_rim_files.back()->ok ? &g_rim_files.back()->body : nullptr;
}
bool load_rim() { return rim_body(g->rim) != nullptr; }  // the GT car's own rim

struct TyreRim {
    std::uint32_t solid = 0;
    const Body *rim = nullptr;
    float size = 0, rim_scale = 1;
    float axle[2] = {0, 0};  // the tyre's middle (x, z): the brakes are scaled about it
    MeshRef mesh;
    std::vector<int> face;  // the flat rim face's strips (entries)
    std::size_t base = 0;   // the rim's first strip entry (the NFS solid's strip count)
};
std::vector<TyreRim> g_tyre_rims;
float g_axle[2] = {0, 0};  // the last tyre's middle (x, z) in its model: the brake models share the wheel's frame

// a texture's mean brightness (0..255), cached: NFS's rubber is dark, its rim parts bright
float brightness(const TextureRef &tex) {
    static std::vector<std::pair<const PreparedTexture *, float>> seen;
    if (!tex || tex->image.rgba.empty()) return -1.0f;
    for (const auto &e : seen)
        if (e.first == tex.get()) return e.second;
    double sum = 0;
    const auto &px = tex->image.rgba;
    for (std::size_t k = 0; k + 3 < px.size(); k += 4) sum += 0.3 * px[k] + 0.59 * px[k + 1] + 0.11 * px[k + 2];
    const float b = static_cast<float>(sum / static_cast<double>(px.size() / 4));
    seen.emplace_back(tex.get(), b);
    return b;
}

// size: the tyre's scale about its middle (car 67: NFS_GT3_WHEEL_SIZE; any other car: 1, its own tyre where it is)
// rim_scale: the rim's size against the largest (the Customize screen's sizes: 1 the largest); a smaller rim gets a
// taller rubber wall (the tyre keeps its outer size)
// (2026-12-14) the frame a car's one-off work was last done in (a tyre built with its rim here: 1 - 1.8 ms; a plate placed,
// plate_part: ~1.2 ms). A car coming near brings both in one frame - frame 1253 of the 16-car night race, 16.0 - 16.8 ms
// in every run (NFS_GT_SLOW_LOG=0.25: BMWZ8_TIRE_FRONT_A 1.77 ms + BMWZ8_LICENSE_PLATE_REA 1.18 ms). The plate waits for
// a frame without one (it is not drawn until then, as a plate without a place). NFS_GT_PLATE_SPREAD=0: in the same frame
std::uint64_t g_one_off_tick = ~0ull;
const TyreRim *tyre_rim(std::uint32_t solid, std::size_t strips, const ModelJob &job, const Body &g_rim, float size, bool own, float rim_scale) {
    // car 67's tyre (the 911 Turbo's) keeps the rules tuned on it; every other tyre (car 68's Carrera GT one included) the
    // other cars' (their own rim lip left out, the face just outboard of the rubber)
    const bool tuned67 = own && g->type == kGt3;
    for (const TyreRim &t : g_tyre_rims)
        if (t.solid == solid && t.base == strips && t.rim == &g_rim && t.size == size && t.rim_scale == rim_scale) return t.mesh ? &t : nullptr;
    TyreRim t;
    t.solid = solid, t.base = strips, t.rim = &g_rim, t.size = size, t.rim_scale = rim_scale;
    g_one_off_tick = native::render_tick();
    const SolidMesh nfs = decode_solid(guest::eSolid{solid});
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (const StripMesh &sm : nfs.strips)
        for (const Vertex &v : sm.vertices) {
            const float p[3] = {v.x, v.y, v.z};
            for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]);
        }
    const float cx = (lo[0] + hi[0]) * 0.5f, cy = (lo[1] + hi[1]) * 0.5f, cz = (lo[2] + hi[2]) * 0.5f, big_r = (hi[2] - lo[2]) * 0.5f;
    t.axle[0] = cx, t.axle[1] = cz;
    if (big_r > 0 && own) g->tyre_radius = std::max(g->tyre_radius, big_r);
    if (!(big_r > 0)) {
        g_tyre_rims.push_back(t);
        return nullptr;
    }
    // the flat rim picture: strips flat in y (within 15 % of the tyre's width) at one end of the tyre, reaching across at
    // least half its radius. Its end is the outboard one: the lead's first try took -y (a note said so) and the rim stood
    // out of the tyre; the 911's front tyre has its picture at +y (+0.091 of -0.181 .. +0.091). No picture found: the end
    // nearer the wheel's point (y 0, where the hub mounts)
    const float width = hi[1] - lo[1];
    std::vector<bool> is_face(nfs.strips.size(), false);
    int side = 0;  // +1: the picture at hi y, -1 at lo y
    for (int pass = 0; pass < 2 && side == 0; ++pass) {
        const float end_y = pass == 0 ? hi[1] : lo[1];
        for (std::size_t i = 0; i < nfs.strips.size(); ++i) {
            const StripMesh &sm = nfs.strips[i];
            if (sm.vertices.empty()) continue;
            float ylo = 1e30f, yhi = -1e30f, rmax = 0;
            for (const Vertex &v : sm.vertices) ylo = std::min(ylo, v.y), yhi = std::max(yhi, v.y), rmax = std::max(rmax, native::exact::hypot(v.x - cx, v.z - cz));
            if (yhi - ylo < 0.15f * width && std::fabs((ylo + yhi) * 0.5f - end_y) < 0.15f * width && rmax > 0.5f * big_r)
                is_face[i] = true, t.face.push_back(sm.entry), side = pass == 0 ? 1 : -1;
        }
    }
    // the outboard end is -y (the helper's note was right: the lead's R1 2026-11-10 15:30 showed the rim behind the brake
    // disc, seen in the floor reflection: the flat strip at +y is the tyre's inner cover, which the search above found
    // first). The flat strips found stay left out either way.
    (void)side;
    side = -1;
    const float face_y = lo[1];
    // only the rubber stays (the lead, 2026-11-10: "the NFS tyre means only the tyre, black rubber like a real car, not
    // the rim": the 911's rim is spokes and a hub modelled in the tyre solid, not only the flat picture, and it covered GT4's):
    // every strip reaching in to under 40 % of the radius from the axle is rim (the rubber's walls end at ~51 %), and every
    // strip with a bright texture (the rim's outer lip stayed: a silver ring between GT4's rim and the rubber, the lead's
    // R1 15:38): the rubber is the dark texture (NFS_GT4_RUBBER_MAX, default 80 of 255)
    static const float rubber_max = [] { const char *e = std::getenv("NFS_GT4_RUBBER_MAX"); return e ? static_cast<float>(std::atof(e)) : 80.0f; }();
    for (std::size_t i = 0; i < nfs.strips.size(); ++i) {
        if (is_face[i]) continue;
        float rmin = 1e30f, rmax = 0;
        for (const Vertex &v : nfs.strips[i].vertices) rmin = std::min(rmin, native::exact::hypot(v.x - cx, v.z - cz)), rmax = std::max(rmax, native::exact::hypot(v.x - cx, v.z - cz));
        const int e = nfs.strips[i].entry;
        const float b = e >= 0 && static_cast<std::size_t>(e) < job.strips.size() ? brightness(job.strips[static_cast<std::size_t>(e)].texture) : -1.0f;
        // (other cars: a strip not reaching out to 80 % of the radius is their rim's outer lip, in a dark texture: the
        // lead's R1 2026-11-10 19:54, silver pieces round the Carrera GT's GT4 rim; the 911's, car 67's, stays as tuned)
        if (rmin < 0.4f * big_r || b > rubber_max || (!tuned67 && rmax < 0.8f * big_r)) is_face[i] = true, t.face.push_back(e);
    }
    // the tyre's inner edge: the smallest distance from the axle of a tyre vertex between half and 92 % of its radius (its
    // walls also reach in to the hub, 0.114 of 0.345: the first try's rim came out a third of the size); none there: 70 %
    // (a 225/40 R18's rim / tyre diameter)
    float inner = 1e30f;
    for (std::size_t i = 0; i < nfs.strips.size(); ++i)
        if (!is_face[i])
            for (const Vertex &v : nfs.strips[i].vertices) {
                const float r = native::exact::hypot(v.x - cx, v.z - cz);
                if (r > big_r * 0.5f && r < big_r * 0.92f) inner = std::min(inner, r);
            }
    if (inner > big_r) inner = big_r * 0.7f;
    const auto env = [](const char *name, float dflt) { const char *e = std::getenv(name); return e ? static_cast<float>(std::atof(e)) : dflt; };
    static const float fill = env("NFS_GT4_RIM_FILL", 1.1f);  // (1.1: its lip over the NFS tyre wall's silver edge, checked on the lead's R1)
    // GT4's rim: its axle (the thinnest extent), its radius, the spoke face's end (the side its hub sits on)
    float glo[3] = {1e30f, 1e30f, 1e30f}, ghi[3] = {-1e30f, -1e30f, -1e30f};
    for (const Prim &p : g_rim.prims)
        for (std::size_t k = 0; k < p.v.size(); k += 12)
            for (int c = 0; c < 3; ++c) glo[c] = std::min(glo[c], p.v[k + c]), ghi[c] = std::max(ghi[c], p.v[k + c]);
    int ax = 0;
    for (int c = 1; c < 3; ++c)
        if (ghi[c] - glo[c] < ghi[ax] - glo[ax]) ax = c;
    const int b1 = (ax + 1) % 3, b2 = (ax + 2) % 3;
    const float gc[3] = {(glo[0] + ghi[0]) * 0.5f, (glo[1] + ghi[1]) * 0.5f, (glo[2] + ghi[2]) * 0.5f};
    float grad = 0;
    double hub = 0;
    int hubs = 0;
    for (const Prim &p : g_rim.prims)
        for (std::size_t k = 0; k < p.v.size(); k += 12) grad = std::max(grad, native::exact::hypot(p.v[k + b1] - gc[b1], p.v[k + b2] - gc[b2]));
    for (const Prim &p : g_rim.prims)
        for (std::size_t k = 0; k < p.v.size(); k += 12)
            if (native::exact::hypot(p.v[k + b1] - gc[b1], p.v[k + b2] - gc[b2]) > grad * 0.85f) hub += p.v[k + ax] - gc[ax], ++hubs;
    // the face is the end its outer lip is at (bbs_002w: the lip at -0.04 .. 0.05, the spokes dished back to 0.15, the hub
    // sunk to 0.22, no barrel; the hub's end, the first try, mounted it backwards)
    const float face_dir = hubs && hub / hubs > 0 ? 1.0f : -1.0f;
    const float face_a = face_dir > 0 ? ghi[ax] : glo[ax];
    if (!(grad > 0)) {
        g_tyre_rims.push_back(t);
        return nullptr;
    }
    // (the lead, 2026-11-10: rim sizes, the largest the first fit) the rubber's wall stretched in to the smaller rim: a
    // point r from the axle -> big_r - (big_r - r) x k, the tread where it was, the inner edge at inner x rim_scale
    const float wall_k = inner < big_r ? (big_r - inner * rim_scale) / (big_r - inner) : 1.0f;
    const auto pulled = [&](float r) { return r < big_r ? big_r - (big_r - r) * wall_k : r; };
    const float tyre_inner = inner * rim_scale * size, rs = tyre_inner * fill / grad;
    // its depth along the axle on its own (the lead, 2026-11-10: "deep enough for the correct rim offset"): GT4's rim is
    // 0.12 of its diameter deep, a real 18" x 8-10J about 0.45; its barrel spans NFS_GT4_RIM_DEPTH (0.85) of the tyre's
    // width, its face NFS_GT4_RIM_RECESS (0.01 m) in from the tyre's outer wall
    static const float depth_frac = env("NFS_GT4_RIM_DEPTH", 0.85f), recess = env("NFS_GT4_RIM_RECESS", 0.01f);
    // only the barrel is lengthened: the face, lip and spokes (every vertex nearer the axle than 80 % of the radius sets
    // how deep they go) keep GT4's own shape at the radius scale; the barrel behind them takes the rest of the depth (the
    // first try stretched it all: the spokes became deep cones, thin lines from the side)
    float spoke_depth = 0;
    for (const Prim &p : g_rim.prims)
        for (std::size_t k = 0; k < p.v.size(); k += 12)
            if (native::exact::hypot(p.v[k + b1] - gc[b1], p.v[k + b2] - gc[b2]) < grad * 0.8f)
                spoke_depth = std::max(spoke_depth, (face_dir > 0 ? ghi[ax] : glo[ax]) * face_dir - p.v[k + ax] * face_dir);
    const float full = ghi[ax] - glo[ax], target = width * size * depth_frac;
    const float barrel = full - spoke_depth, barrel_scale = barrel > 1e-4f ? std::max(rs, (target - spoke_depth * rs) / barrel) : rs;
    const auto depth_of = [&](float d) { return d <= spoke_depth ? d * rs : spoke_depth * rs + (d - spoke_depth) * barrel_scale; };
    float tyre_face_y = cy + (face_y - cy) * size - static_cast<float>(side) * recess;
    if (!tuned67) {
        // other cars' tyres (the lead's R1s 2026-11-10 19:54, Carrera GT, McLaren F1 / F1 LM: the lip broken up behind the
        // rubber; meeting the inner edge instead, 1.0, showed the tyres' silver edge): the rubber's wall where the lip lies
        // (out to the lip's radius) bulges further out than on the 911's: the face NFS_GT4_RIM_PROUD (0.003 m) outboard of it
        static const float proud = env("NFS_GT4_RIM_PROUD", 0.003f);
        // (outboard is -y: side is -1 above)
        float wall = 1e30f;
        for (std::size_t i = 0; i < nfs.strips.size(); ++i)
            if (!is_face[i])
                for (const Vertex &v : nfs.strips[i].vertices)
                    if (pulled(native::exact::hypot(v.x - cx, v.z - cz)) < inner * rim_scale * fill * 1.05f) wall = std::min(wall, v.y);
        if (wall < 1e29f) tyre_face_y = std::min(tyre_face_y, cy + (wall - cy) * size - proud);
    }
    // GT4 (a = axle, b1, b2) -> NFS (y, x, z): y = the face - side x depth (inboard), x / z in the plane; x flipped when
    // the map would be a reflection (its determinant: xs x face_dir x side), so triangles keep their winding
    // (rows x (0, xs, 0), y (side x face_dir, 0, 0), z (0, 0, 1): determinant -xs x side x face_dir, kept positive)
    const float xs = face_dir * static_cast<float>(side) > 0 ? -1.0f : 1.0f;
    auto mesh = std::make_shared<SolidMesh>();
    mesh->solid = 0, mesh->name_hash = 0x67F7B020u;
    for (std::size_t i = 0; i < nfs.strips.size(); ++i) {
        if (is_face[i]) continue;
        StripMesh sm = nfs.strips[i];
        for (Vertex &v : sm.vertices) {
            const float r = native::exact::hypot(v.x - cx, v.z - cz), f = r > 1e-6f && rim_scale != 1.0f ? pulled(r) / r : 1.0f;
            v.x = cx + (v.x - cx) * f * size, v.y = cy + (v.y - cy) * size, v.z = cz + (v.z - cz) * f * size;
        }
        mesh->triangles += sm.indices.size() / 3;
        mesh->strips.push_back(std::move(sm));
    }
    for (std::size_t pi = 0; pi < g_rim.prims.size(); ++pi) {
        const Prim &p = g_rim.prims[pi];
        StripMesh sm;
        sm.entry = static_cast<int>(strips + pi);
        for (std::size_t k = 0; k < p.v.size(); k += 12) {
            const float depth = (face_a - p.v[k + ax]) * face_dir;  // >= 0: into the barrel
            const float pos[3] = {cx + xs * (p.v[k + b1] - gc[b1]) * rs, tyre_face_y - static_cast<float>(side) * depth_of(depth), cz + (p.v[k + b2] - gc[b2]) * rs};
            // (normals under the stretch: the axle part / the depth scale, the plane parts / the radius scale)
            float n[3] = {xs * p.v[k + 3 + b1] / rs, static_cast<float>(side) * face_dir * p.v[k + 3 + ax] / (depth <= spoke_depth ? rs : barrel_scale), p.v[k + 3 + b2] / rs};
            const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (nl > 0) n[0] /= nl, n[1] /= nl, n[2] /= nl;
            sm.vertices.push_back(vertex_of(p, k, pos, n, kWheelBright));
        }
        sm.indices = p.idx;
        // double-sided (the lead's R1 2026-11-10 15:34: the spokes mostly missing, the rim hollow): GTPS2ModelTool's OBJ
        // gives GT4's strips as triangles of both windings and the renderer culls back faces: every triangle again,
        // reversed, on copies of its vertices with the normal turned round
        const std::size_t nv = sm.vertices.size();
        if (nv * 2 <= 65535) {
            for (std::size_t k = 0; k < nv; ++k) {
                Vertex v = sm.vertices[k];
                v.nx = static_cast<std::int8_t>(-v.nx), v.ny = static_cast<std::int8_t>(-v.ny), v.nz = static_cast<std::int8_t>(-v.nz);
                sm.vertices.push_back(v);
            }
            for (std::size_t k = 0; k + 2 < p.idx.size(); k += 3)
                sm.indices.push_back(static_cast<std::uint16_t>(p.idx[k] + nv)), sm.indices.push_back(static_cast<std::uint16_t>(p.idx[k + 2] + nv)),
                    sm.indices.push_back(static_cast<std::uint16_t>(p.idx[k + 1] + nv));
        }
        mesh->triangles += sm.indices.size() / 3;
        mesh->strips.push_back(std::move(sm));
    }
    t.mesh = mesh;
    native::upload_ahead(mesh, nullptr);  // (H95) its GPU copy on the upload thread
    std::fprintf(stderr, "[gt3] GT4 rim in the NFS tyre: tyre radius %.3f, inner %.3f (x %.2f), rim scale %.3f, face at y %.3f (outboard %s), %zu NFS rim strips left out\n",
                 static_cast<double>(big_r), static_cast<double>(inner), static_cast<double>(size), static_cast<double>(rs),
                 static_cast<double>(tyre_face_y), side > 0 ? "+y" : "-y", t.face.size());
    g_tyre_rims.push_back(t);
    return &g_tyre_rims.back();
}

bool rim_in_tyre(ModelJob &job, std::uint32_t solid, const Body *rim, float size, bool own, float rim_scale) {
    static const bool on = [] { const char *e = std::getenv("NFS_GT4_RIM"); return !(e && *e == '0'); }();
    if (!on || !rim) return false;
    const Body &g_rim = *rim;
    const TyreRim *t = tyre_rim(solid, job.strips.size(), job, g_rim, size, own, rim_scale);
    if (t) g_axle[0] = t->axle[0], g_axle[1] = t->axle[1];
    if (!t) return false;
    // the rim's strips: the flat face's (NFS's rim lighting and reflection), else the job's biggest drawn grouped strip
    // (a lit one with the env pass first: the 911's rim parts are VU1 flags 0x4180, material 0, its chrome; the flat rim
    // picture is unlit, flags 0, no material: the first try took it and the GT4 rim was a flat bright texture, the lead)
    int tmpl = -1;
    for (int pass = 0; pass < 2 && tmpl < 0; ++pass)
        for (const int e : t->face) {
            if (e < 0 || static_cast<std::size_t>(e) >= job.strips.size()) continue;
            const ModelJob::Strip &c = job.strips[static_cast<std::size_t>(e)];
            if (c.drawn && c.group >= 0 && (pass == 1 || ((c.flags & 0x100u) && c.material >= 0))) {
                tmpl = e;
                break;
            }
        }
    // (H90, the lead: the S15 / S2000's rims "not lit": the Z8 / Viper tyres' rim strips have no lit chrome one) roster
    // imports: any lit strip with the env pass in the tyre before an unlit rim strip. (H92, the lead 2026-11-16: the
    // aftermarket rims chosen in Select Rims "not lit", as the 911 GT3's BBS first was: every GT4 rim, own or chosen)
    if ((tmpl < 0 || !(job.strips[static_cast<std::size_t>(tmpl)].flags & 0x100u) || job.strips[static_cast<std::size_t>(tmpl)].material < 0))
        for (std::size_t i = 0; i < job.strips.size(); ++i)
            if (job.strips[i].drawn && job.strips[i].group >= 0 && (job.strips[i].flags & 0x100u) && job.strips[i].material >= 0) {
                tmpl = static_cast<int>(i);
                break;
            }
    for (std::size_t i = 0; tmpl < 0 && i < job.strips.size(); ++i)
        if (job.strips[i].drawn && job.strips[i].group >= 0) tmpl = static_cast<int>(i);
    if (tmpl < 0) return false;
    const ModelJob::Strip like = job.strips[static_cast<std::size_t>(tmpl)];
    // (2026-11-18: with GT cars among the AI the type alternated every draw: ~43000 lines a run from the game thread) once a type
    static std::vector<std::int32_t> told_types;
    if (std::find(told_types.begin(), told_types.end(), g->type) == told_types.end() && told_types.size() < 256) {
        told_types.push_back(g->type);
        std::fprintf(stderr, "[gt3] car %d's GT4 rim drawn like NFS strip %d: VU1 flags 0x%X (env pass %s), material %d, group %d (%s)\n",
                     g->type, tmpl, like.flags, (like.flags & 0x100u) ? "on" : "off", like.material, like.group,
                     like.group >= 0 && job.groups[static_cast<std::size_t>(like.group)].env ? "the group has env" : "no env in the group");
    }
    for (const int e : t->face)
        if (e >= 0 && static_cast<std::size_t>(e) < job.strips.size()) job.strips[static_cast<std::size_t>(e)].texture = nullptr;
    for (const Prim &p : g_rim.prims) {
        ModelJob::Strip s = like;
        if (g_rim.matte) s.flags &= ~0x100u;
        s.texture = p.texture >= 0 && p.texture < static_cast<int>(g_rim.textures.size()) ? g_rim.textures[static_cast<std::size_t>(p.texture)] : nullptr;
        job.strips.push_back(s);
    }
    job.mesh = t->mesh;
    return true;
}

// (H83 step B) the rim the Customize screen chose for a car type: a GT4 one ("gt4:<id>"); car 67 without one (none chosen,
// its stock, or an NFS car's rim: step B2) keeps its own (BBS); nullptr: the car's own rim
// "gt4:<id>@<scale>": a smaller size of that rim (scale < 1; none: the largest); a GT car (67, 68) without a GT4 rim chosen
// (none, its stock, an NFS car's: step B2) keeps its own
const Body *car_rim(std::int32_t type, float *scale) {
    *scale = 1.0f;
    const std::string *chosen = native::customize::chosen_rim(type);
    if (chosen && chosen->rfind("gt4:", 0) == 0) {
        std::string id = chosen->substr(4);
        const std::size_t at = id.find('@');
        if (at != std::string::npos) {
            const float k = static_cast<float>(std::atof(id.c_str() + at + 1));
            if (k > 0.5f && k <= 1.0f) *scale = k;
            id.resize(at);
        }
        if (const Body *b = rim_body(id)) return b;
        *scale = 1.0f;
    }
    const Car *c = car_of(type);
    // (H90, the lead 2026-11-15: "the default rim size equal to the medium BBS") a roster import's own rim at the BBS M
    // size (customize.cpp kSizeSuffix "@0.955": both rims fill the same tyre edge at 1, so the same drawn size)
    if (c && c->rim_911) *scale = kDefaultRimScale;
    return c ? rim_body(c->rim) : nullptr;
}

// (the lead, 2026-11-10) with a smaller rim the brake (disc and caliper) is scaled the same about the axle (in the wheel's
// plane: x, z), so it stays inside the rim; its models cached per solid and scale
bool scaled_brake(ModelJob &job, std::uint32_t solid, float scale) {
    if (scale >= 1.0f || !job.mesh) return false;
    struct Scaled {
        std::uint32_t solid;
        std::size_t strips;
        float scale, axle[2];
        MeshRef mesh;
    };
    static std::vector<Scaled> cache;
    for (const Scaled &c : cache)
        if (c.solid == solid && c.strips == job.strips.size() && c.scale == scale && c.axle[0] == g_axle[0] && c.axle[1] == g_axle[1]) {
            job.mesh = c.mesh;
            return true;
        }
    // (decoded here, as tyre_rim does: the job's mesh may still be waiting for the background decode, empty: the lead's
    // medium size had no brakes, its copy made empty and kept)
    auto mesh = std::make_shared<SolidMesh>(decode_solid(guest::eSolid{solid}));
    if (mesh->strips.empty()) return false;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (StripMesh &sm : mesh->strips)
        for (Vertex &v : sm.vertices) {
            const float p[3] = {v.x, v.y, v.z};
            for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]);
            v.x = g_axle[0] + (v.x - g_axle[0]) * scale, v.z = g_axle[1] + (v.z - g_axle[1]) * scale;
        }
    if (cache.size() < 4) std::fprintf(stderr, "[gt3] brake %s scaled %.3f about the axle (x %.3f, z %.3f); its box x %.3f .. %.3f, z %.3f .. %.3f\n", solid_name(solid).c_str(),
                                       static_cast<double>(scale), static_cast<double>(g_axle[0]), static_cast<double>(g_axle[1]), static_cast<double>(lo[0]),
                                       static_cast<double>(hi[0]), static_cast<double>(lo[2]), static_cast<double>(hi[2]));
    native::upload_ahead(mesh, nullptr);  // (H95)
    cache.push_back({solid, job.strips.size(), scale, {g_axle[0], g_axle[1]}, mesh});
    if (cache.size() > 64) cache.erase(cache.begin());
    job.mesh = mesh;
    return true;
}

// (H83 step B) the type of the car a model draw belongs to: in a race the player's car (its CarRenderInfo, Car +0x4B0,
// holds the eModel; its CarTypeInfo +0x534 the type); in the front end the 3D car whose CarRenderInfo holds it
// (FrontEndRenderingCarList, as car67_draw); -1: another car's or none
std::int32_t drawn_type(std::uint32_t model) {
    if (!model) return -1;
    if (ps2::ld32(game::InGameFlag)) {
        const RaceCar *rc = race_car_of(model);  // (2026-11-18: any race car's, not only the player's)
        return rc ? rc->type : -1;
    }
    const std::uint32_t head = game::FrontEndRenderingCarList;
    std::uint32_t node = ps2::ld32(head);
    for (int k = 0; node && node != head && k < 16; node = ps2::ld32(node), ++k) {
        const std::uint32_t info = ps2::ld32(node + 8u);
        if (info && model >= info && model < info + 0x930u) return static_cast<std::int32_t>(ps2::ld32(node + 0xCu));
    }
    return -1;
}

// car 67's tyre / brake / blur draws (step 0c)
bool wheel_part(ModelJob &job, const std::string &part, const Mat &matrix, std::uint32_t solid) {
    const bool tyre = part.rfind("_TIRE_", 0) == 0, brake = part.rfind("_BRAKE_", 0) == 0, blur = part.rfind("_WHEEL_BLUR", 0) == 0;
    if (!(tyre || brake || blur) || !wheels_on() || g->car_frame != native::render_tick() || !load_wheels()) return false;
    // (2026-11-18) this car's own body draw this frame (several cars of one type in a race)
    const Mat *placed = nullptr;
    for (const Car::Placed &pl : g->placed)
        if (pl.ri == g_draw_ri && pl.frame == native::render_tick()) placed = &pl.matrix;
    if (g_draw_ri && !placed) return false;
    if (tyre ? !make_wheels(job.mesh.get(), solid) : !g->wheels[0].mesh) return false;
    if (blur) {
        for (ModelJob::Strip &s : job.strips) s.texture = nullptr;
        job.own_strips_hidden = true;
        return true;
    }
    // the wheel's point in the car's frame (the body draw's rows: forward x, left y, up z)
    const Mat &car = placed ? *placed : g->car_matrix;
    const float rel[3] = {matrix[12] - car[12], matrix[13] - car[13], matrix[14] - car[14]};
    auto along = [&](int row) {
        const float *r = &car[static_cast<std::size_t>(row * 4)];
        const float rr = r[0] * r[0] + r[1] * r[1] + r[2] * r[2];
        return rr > 0 ? (rel[0] * r[0] + rel[1] * r[1] + rel[2] * r[2]) / rr : 0.0f;
    };
    const float x = along(0), y = along(1);
    const int at = (g->wheels[0].centre[0] > 0) == (x > 0) ? 0 : 1;  // the axle on this side of the car's middle
    const Wheel &w = g->wheels[at];
    const bool left = y > 0;
    const float to_x = w.centre[0];
    // (H90) a roster import's tyres stay at its physics wheels sideways (new_cars.cpp sets their track from the GT3 body:
    // scripts/gt3_import.py, the drawn tyre's outer face at the GT3 tyre's); along the car in the GT3 body's arches
    const float to_y = g->rim_911 ? y + (left ? g->nfs_out : -g->nfs_out) : (left ? -w.centre[1] : w.centre[1]);
    // NFS's tyre middle (or, for a tyre, its wheel point: the GT3 mesh is centred on it) -> the GT3 tyre's middle
    // (the NFS tyre with GT4's rim: its middle is off its wheel point as the brake's is: moved the same way; the lead,
    // 2026-11-10: "the tyre is not flush with the body": NFS_GT4_TRACK_OUT (m, default 0) further out on each side)
    static const bool gt4_on = [] { const char *e = std::getenv("NFS_GT4_RIM"); return !(e && *e == '0'); }();
    const bool gt4 = gt4_on && load_rim();
    // (H84) per car: car 67 NFS_GT4_TRACK_OUT as before, car 68 NFS_ZONDA_TRACK_OUT (its physics wheels moved the same)
    if (!g->track_read) {
        g->track_read = 1;
        const char *const e = g->track_env ? std::getenv(g->track_env) : nullptr;
        g->track_out = e ? static_cast<float>(std::atof(e)) : g->track_default;  // (cars 68, 69: the lead's 0.03; 70: 0.004)
    }
    const float track_out = g->track_out;
    const float from_y = brake || (tyre && gt4) ? y + (left ? g->nfs_out : -g->nfs_out) : y;
    // (H84) car 68 widens its rear only (the lead: "the front wheels need to be the same as before")
    const bool widened = (g->type != 68 && g->type != 69) || at == 1;  // (car 69, the Zonda race car on the same chassis: as 68)
    const float out_y = (tyre || brake) && widened ? (left ? track_out : -track_out) * (gt4 ? 1.0f : 0.0f) : 0.0f;
    // (the lead, 2026-11-10: "the tyre rubber is clipping a bit through the ground": the NFS tyre at 0.93 dropped by the
    // difference sat on the road's surface; NFS_GT4_TYRE_LIFT, default 0.008 m, above it)
    static const float lift = [] { const char *e = std::getenv("NFS_GT4_TYRE_LIFT"); return e ? static_cast<float>(std::atof(e)) : 0.010f; }();  // (the lead: the car 1 cm higher)
    // (the lead's R1 2026-11-10 16:12: "the wheel dips into the ground, the shadow is drawn on the rim") with GT4's rim the
    // drawn tyre is NFS's at NFS_GT3_WHEEL_SIZE (0.93): radius 0.345 x 0.93 = 0.321 against the physics' WheelInfo Radius
    // (+0x120 + 0x20 i, +0x0C: 0.319 front, 0.317 rear: NFS's own 0.345 tyre already sits 2.6 cm in the road); the GT3
    // wheels' drop (0.024, to put the smaller GT3 tyre on the road) sank it: dropped only by how much bigger it is than the
    // physics' wheel, then the lift
    float drop = w.drop;
    if ((tyre || brake) && gt4 && g->tyre_radius > 0) {
        const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
        float phys = 0;
        if (array >= 0x100000u && array < 0x8000000u) {
            const std::uint32_t r = ps2::ld32(array + static_cast<std::uint32_t>(g->type) * 0x560u + 0x120u + (at == 0 ? 0u : 2u) * 0x20u + 0x0Cu);
            std::memcpy(&phys, &r, 4);
        }
        const float size = g->rim_911 && g->axle_size[at] > 0 ? g->axle_size[at] : tuned("NFS_GT3_WHEEL_SIZE", g->wheel_size);
        if (phys > 0.1f && phys < 1.0f) drop = std::max(0.0f, g->tyre_radius * size - phys);
        if (g->rim_911) drop = -tyre_up(g->tyre_radius * size, at);  // (H90) its bottom on the road (no lift below)
    }
    // (H84, the lead: "move the drawn wheels at the front inward as well") car 68's front tyres centred on their physics
    // wheels (the Carrera GT's WheelInfo y, kept as before) instead of the GT3 arch's +-0.861; NFS_ZONDA_FRONT_IN (m per side,
    // default 0) further inward
    float in_y = 0;
    if ((g->type == 68 || g->type == 69) && at == 0 && (tyre || brake)) {
        // (the lead's values, 2026-11-10: NFS_ZONDA_FRONT_IN=-0.01 "this is good": 1 cm out per side by default)
        static const float front_in = [] { const char *e = std::getenv("NFS_ZONDA_FRONT_IN"); return e ? static_cast<float>(std::atof(e)) : -0.01f; }();
        in_y = (y - to_y) + (left ? -front_in : front_in);
        static int told = 0;
        if (told++ < 2) std::fprintf(stderr, "[gt3] car 68's front wheels drawn at y %+.3f (its physics wheel; the arch was %+.3f; NFS_ZONDA_FRONT_IN %.3f)\n", y + (left ? -front_in : front_in), to_y, front_in);
    }
    const float dx = to_x - x, dy = to_y - from_y + out_y + in_y, dz = -drop + ((tyre || brake) && gt4 && !g->rim_911 ? lift : 0.0f);
    Mat moved = matrix;
    for (int k = 0; k < 3; ++k)
        moved[static_cast<std::size_t>(12 + k)] += dx * car[static_cast<std::size_t>(k)] + dy * car[static_cast<std::size_t>(4 + k)] + dz * car[static_cast<std::size_t>(8 + k)];
    const float wheel_size = g->rim_911 && g->axle_size[at] > 0 ? g->axle_size[at] : tuned("NFS_GT3_WHEEL_SIZE", g->wheel_size);
    float rim_scale = 1.0f;
    const Body *rim67 = car_rim(g->type, &rim_scale);
    if (brake && gt4) scaled_brake(job, solid, rim_scale);
    if (tyre && !rim_in_tyre(job, solid, rim67, wheel_size, true, rim_scale)) {  // GT4's rim in NFS's tyre; else (NFS_GT4_RIM=0, no rim file) the GT3 wheel
        if (!put_in(job, w.body.prims, w.body.textures, w.mesh, g->wheel_shifted[at], true)) return false;
    }
    job.matrix = moved;
    return true;
}

// (step 4, the lead 2026-11-18: "number plates we need to use HP2's") a GT car's plates are HP2's: the model car's plate models
// (<base>_LICENSE_PLATE_FRONT / _REAR, CarRenderInfo's LicensePlates, drawn with the car's matrix) moved onto the GT body and
// worn with the car's own plate (scripts/hp2_plates.py: HP2's plate with its short name; without one the model car's, which
// reads the model car's name). Where: the plate's centre kept at the model car's height and sideways place, moved along the
// car to the GT body's outer skin there (a ray along the length into the fitted body), turned about the car's left axis to
// the skin's slope there (at most 35 degrees from the model car's plate), 3 mm out; then the body's own rake and lowering
// (as the lamps: place_flares). The fit page moves it (plate_<front|rear>_up / _out, m; _tilt, degrees) or takes it off
// (_off 1). NFS_GT_PLATES=0: hidden, as before. Its damage (a plate knocked off) and culling stay the game's
bool plate_part(ModelJob &job, const std::string &part, const Mat &matrix, std::uint32_t solid) {
    static const bool on = [] { const char *e = std::getenv("NFS_GT_PLATES"); return !(e && *e == '0'); }();
    if (!on || !g->mesh || g->type == 139) return false;  // (the Ford GT90: no number plates, its own Ford ovals - the lead, "it is a one off car")
    // (2026-12-22, the car select's Esprit and Saleen without plates) NFS_GT_PLATE_LOG=1: why a plate is not drawn, once per car and reason
    static const bool why_log = std::getenv("NFS_GT_PLATE_LOG") != nullptr;
    static std::set<std::pair<int, int>> told_why;
    const auto why = [&](int reason, const char *text) {
        if (why_log && told_why.insert({g->type, reason}).second)
            std::fprintf(stderr, "[gt3] car %d's plate (%s) not drawn: %s (render tick %llu)\n", g->type, part.c_str(), text, static_cast<unsigned long long>(native::render_tick()));
        return false;
    };
    const Mat *placed = nullptr;
    for (const Car::Placed &pl : g->placed)
        if (pl.ri == g_draw_ri && pl.frame == native::render_tick()) placed = &pl.matrix;
    if (g_draw_ri && !placed) return why(1, "the body not placed yet this frame");
    // the model car's plate: its box's centre and its facing (the area-weighted normal in the x-z plane, outward); front or
    // rear by where it sits along the car (x) - its name does not say: HP2 cuts solid names at 23
    // letters (VIPERGTS_LICENSE_PLATE_ for both)
    struct From {
        float centre[3], angle, half_w, half_h;  // (half its width along y, half its height along z)
    };
    static std::map<std::uint32_t, From> froms;
    auto fi = froms.find(solid);
    if (fi == froms.end()) {
        const SolidMesh nfs = decode_solid(guest::eSolid{solid});
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (const StripMesh &s : nfs.strips)
            for (const Vertex &v : s.vertices) {
                const float p[3] = {v.x, v.y, v.z};
                for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]);
            }
        if (lo[0] > hi[0]) return why(2, "the model car's plate has no vertices");
        const float out = (lo[0] + hi[0]) >= 0 ? 1.0f : -1.0f;  // which way the plate faces along the car (x)
        double nx = 0, nz = 0;
        for (const StripMesh &s : nfs.strips)
            for (std::size_t i = 0; i + 2 < s.indices.size(); i += 3) {
                const Vertex &a = s.vertices[s.indices[i]], &b = s.vertices[s.indices[i + 1]], &c = s.vertices[s.indices[i + 2]];
                const float u[3] = {b.x - a.x, b.y - a.y, b.z - a.z}, w[3] = {c.x - a.x, c.y - a.y, c.z - a.z};
                const float n[3] = {u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]};
                const float sg = n[0] * out >= 0 ? 1.0f : -1.0f;  // (either winding: outward)
                nx += sg * n[0], nz += sg * n[2];
            }
        From fr{{(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f}, 0, (hi[1] - lo[1]) * 0.5f, (hi[2] - lo[2]) * 0.5f};
        fr.angle = (nx * nx + nz * nz) > 0 ? static_cast<float>(native::exact::atan2(nz, nx)) : (out > 0 ? 0.0f : 3.14159265f);
        fi = froms.emplace(solid, fr).first;
    }
    const From &from = fi->second;
    const bool front = from.centre[0] > 0;  // (HP2's car models: the rear at -x - every legible _LICENSE_PLATE_R.. there)
    const std::size_t end = front ? 0 : 1;
    const float *fv = &g->plate_fit[end * 4];
    if (fv[3] > 0.5f) return why(3, "switched off on the fit page");
    Car::PlateSpot &sp = g->plate_spot[end];
    const std::array<float, 8> values = g->plate_fit;
    if (sp.mesh != g->mesh.get() || sp.solid != solid || sp.values != values) {
        const std::uint64_t waited = sp.waited;
        sp = Car::PlateSpot{};
        sp.mesh = g->mesh.get(), sp.solid = solid, sp.values = values;
        for (int k = 0; k < 3; ++k) sp.from[k] = from.centre[k];
        sp.from_angle = from.angle;
        const float out = sp.from[0] >= 0 ? 1.0f : -1.0f;
        // (the lead 2026-11-19: "place the new plates where the old plates sit") a GT4 body with its own plate on this end
        // (Body::gt_plates, hidden from the body): HP2's there - its centre and facing fitted as the body's (the lamps' way),
        // turned from the model car's plate to it (no limit), 3 mm out; the fit page's up / out / tilt on top
        for (const std::array<float, 8> &q : g->body.gt_plates) {
            float c[3], n[3];
            g->fit.point(q.data(), c);
            g->fit.dir(q.data() + 3, n, 1.0f);
            if ((c[0] > 0) != front) continue;
            float turn = native::exact::atan2(n[2], n[0]) - sp.from_angle;
            while (turn > 3.14159265f) turn -= 6.2831853f;
            while (turn < -3.14159265f) turn += 6.2831853f;
            turn += out * fv[2] * 3.14159265f / 180.0f;
            sp.angle = turn;
            const float facing = sp.from_angle + turn;
            sp.centre[0] = c[0] + (0.003f + fv[1]) * native::exact::cos(facing), sp.centre[1] = c[1];
            sp.centre[2] = c[2] + fv[0] + (0.003f + fv[1]) * native::exact::sin(facing);
            // (the lead 2026-12-22: "evo 4's plate looks like it is streched" - the BMW Z8's long euro plate under a 2:1 JDM picture) the
            // model car's plate scaled to the GT body's plate's size about its centre (its width across, its height up)
            static const bool sized = [] { const char *e = std::getenv("NFS_GT_PLATE_SCALE"); return !(e && *e == '0'); }();  // (testing: =0 the model car's plate at its own size)
            if (sized && from.half_w > 0.01f && from.half_h > 0.01f && q[6] > 0.01f && q[7] > 0.01f)
                sp.scale_w = q[6] * g->fit.scale / from.half_w, sp.scale_h = q[7] * g->fit.scale / from.half_h;
            sp.ok = true;
            if (static int told = 0; told++ < 40)
                std::fprintf(stderr, "[gt3] car %d's %s plate (scaled %.2f x %.2f): HP2's where the GT body's sat, at (%.3f, %.3f, %.3f) (that one %.2f x %.2f m; the model car's at (%.3f, %.3f, %.3f)), turned %+.1f deg\n",
                             g->type, front ? "front" : "rear", sp.scale_w, sp.scale_h, sp.centre[0], sp.centre[1], sp.centre[2], 2 * q[6] * g->fit.scale, 2 * q[7] * g->fit.scale,
                             sp.from[0], sp.from[1], sp.from[2], turn * 180.0f / 3.14159265f);
            break;
        }
        if (!sp.ok) {
            // (2026-12-14) one piece of one-off work a frame (g_one_off_tick). The plate is drawn before the car's
            // tyres, so it cannot see a tyre built later in its frame, and the tyre's nearest model can come a frame
            // after the plate (the day drive's frame 890: asked at 889, the tyre at 890): its search waits two frames
            // from the one it was first asked in, and on while that frame has had a one-off already
            static const bool spread = [] { const char *e = std::getenv("NFS_GT_PLATE_SPREAD"); return !(e && *e == '0'); }();
            if (spread && (waited == ~0ull || native::render_tick() - waited < 2 || g_one_off_tick == native::render_tick())) {
                sp = Car::PlateSpot{};
                sp.waited = waited == ~0ull ? native::render_tick() : waited;
                return false;
            }
            g_one_off_tick = native::render_tick();
            // the GT body's outer skin along the car: x at (y, z), the outermost hit (none: NaN)
            // (2026-12-13: the search below asks ~1,400 times and each walked every triangle of the body - 35 - 40 ms on the
            // game thread the first time a car's plate was drawn, the lead's "hitches as I pass an opponent". Now the
            // triangles whose y-z box touches the search's own rectangle are listed once and only those are tried: the same
            // triangles pass, in the same order, so the same answer; a point outside the rectangle walks them all as before)
            struct Tri {
                float a[3], b[3], c[3];
            };
            const float near_pad = 0.02f;
            const float near_y[2] = {sp.from[1] - 1.3f * from.half_w - near_pad, sp.from[1] + 1.3f * from.half_w + near_pad};
            const float near_z[2] = {sp.from[2] - 0.25f - 1.5f * from.half_h - std::fabs(fv[0]) - near_pad, sp.from[2] + 0.20f + 1.5f * from.half_h + std::fabs(fv[0]) + near_pad};
            std::vector<Tri> near_tris;
            for (const StripMesh &s : g->mesh->strips)
                for (std::size_t i = 0; i + 2 < s.indices.size(); i += 3) {
                    const Vertex &a = s.vertices[s.indices[i]], &b = s.vertices[s.indices[i + 1]], &c = s.vertices[s.indices[i + 2]];
                    if (std::max({a.y, b.y, c.y}) < near_y[0] - near_pad || std::min({a.y, b.y, c.y}) > near_y[1] + near_pad ||
                        std::max({a.z, b.z, c.z}) < near_z[0] - near_pad || std::min({a.z, b.z, c.z}) > near_z[1] + near_pad)
                        continue;
                    near_tris.push_back(Tri{{a.x, a.y, a.z}, {b.x, b.y, b.z}, {c.x, c.y, c.z}});
                }
            // (2026-12-14: still 3 - 4 ms a plate - ~1,400 rays x every listed triangle - and the 16-car night race's three
            // slowest game-thread frames (1253: 12 ms in CarRenderInfo::Render) were each a car's plates met for the first
            // time.) The listed triangles in a 32 x 32 grid over the rectangle, each in the cells its y-z box touches (padded
            // past the test's own tolerance); a ray tries its cell's. A ray's answer is the largest x among the triangles
            // it passes, so the order does not matter: the same triangles pass, the same answer. Slivers (their test's
            // division is too coarse to bound by a box) are tried for every ray. NFS_GT_PLATE_GRID=0: every listed
            // triangle a ray, as before; =check: both, a line when they differ
            constexpr int kGrid = 32;
            static const int grid_mode = [] { const char *e = std::getenv("NFS_GT_PLATE_GRID"); return !e ? 1 : *e == '0' ? 0 : std::strcmp(e, "check") == 0 ? 2 : 1; }();
            std::vector<std::vector<std::uint32_t>> cells(static_cast<std::size_t>(kGrid * kGrid));
            std::vector<std::uint32_t> slivers;
            const float cell_y = (near_y[1] - near_y[0]) / kGrid, cell_z = (near_z[1] - near_z[0]) / kGrid;
            const auto cell = [](float v, float lo, float size) { return std::clamp(static_cast<int>((v - lo) / size), 0, kGrid - 1); };
            for (std::uint32_t ti = 0; grid_mode && ti < near_tris.size(); ++ti) {
                const Tri &t = near_tris[ti];
                const float d = (t.b[1] - t.a[1]) * (t.c[2] - t.a[2]) - (t.c[1] - t.a[1]) * (t.b[2] - t.a[2]);
                if (!(std::fabs(d) >= 1e-9f)) continue;  // (the test passes none of these)
                const float ylo = std::min({t.a[1], t.b[1], t.c[1]}), yhi = std::max({t.a[1], t.b[1], t.c[1]});
                const float zlo = std::min({t.a[2], t.b[2], t.c[2]}), zhi = std::max({t.a[2], t.b[2], t.c[2]});
                if (std::fabs(d) < 1e-6f || !std::isfinite(ylo + yhi + zlo + zhi)) {
                    slivers.push_back(ti);
                    continue;
                }
                const float py = 2e-3f * (yhi - ylo) + 1e-5f, pz = 2e-3f * (zhi - zlo) + 1e-5f;
                for (int iz = cell(zlo - pz, near_z[0], cell_z); iz <= cell(zhi + pz, near_z[0], cell_z); ++iz)
                    for (int iy = cell(ylo - py, near_y[0], cell_y); iy <= cell(yhi + py, near_y[0], cell_y); ++iy)
                        cells[static_cast<std::size_t>(iz * kGrid + iy)].push_back(ti);
            }
            const auto try_tri = [&](const float *a, const float *b, const float *c, float y0, float z0, float &best) {
                // (y, z) inside the triangle's shadow on the y-z plane
                const float d = (b[1] - a[1]) * (c[2] - a[2]) - (c[1] - a[1]) * (b[2] - a[2]);
                if (std::fabs(d) < 1e-9f) return;
                const float l1 = ((y0 - a[1]) * (c[2] - a[2]) - (c[1] - a[1]) * (z0 - a[2])) / d;
                const float l2 = ((b[1] - a[1]) * (z0 - a[2]) - (y0 - a[1]) * (b[2] - a[2])) / d;
                if (l1 < -1e-4f || l2 < -1e-4f || l1 + l2 > 1.0001f) return;
                best = std::max(best, (a[0] + l1 * (b[0] - a[0]) + l2 * (c[0] - a[0])) * out);
            };
            const auto skin = [&](float y0, float z0) {
                float best = -1e30f;
                if (y0 >= near_y[0] && y0 <= near_y[1] && z0 >= near_z[0] && z0 <= near_z[1]) {
                    if (grid_mode) {
                        for (const std::uint32_t ti : cells[static_cast<std::size_t>(cell(z0, near_z[0], cell_z) * kGrid + cell(y0, near_y[0], cell_y))])
                            try_tri(near_tris[ti].a, near_tris[ti].b, near_tris[ti].c, y0, z0, best);
                        for (const std::uint32_t ti : slivers) try_tri(near_tris[ti].a, near_tris[ti].b, near_tris[ti].c, y0, z0, best);
                    }
                    if (grid_mode != 1) {
                        float all = -1e30f;
                        for (const Tri &t : near_tris) try_tri(t.a, t.b, t.c, y0, z0, all);
                        static unsigned long asked = 0, differ = 0;
                        ++asked;
                        if (grid_mode == 2 && all != best && ++differ <= 10)
                            std::fprintf(stderr, "[gt3] plate grid: car %d's ray at (%.4f, %.4f) gives %.6f, every triangle %.6f\n", g->type, y0, z0, best, all);
                        if (grid_mode == 2 && asked % 2000 == 0) std::fprintf(stderr, "[gt3] plate grid: %lu rays checked, %lu differ\n", asked, differ);
                        best = all;
                    }
                } else {
                    for (const StripMesh &s : g->mesh->strips)
                        for (std::size_t i = 0; i + 2 < s.indices.size(); i += 3) {
                            const Vertex &a = s.vertices[s.indices[i]], &b = s.vertices[s.indices[i + 1]], &c = s.vertices[s.indices[i + 2]];
                            const float pa[3] = {a.x, a.y, a.z}, pb[3] = {b.x, b.y, b.z}, pc[3] = {c.x, c.y, c.z};
                            try_tri(pa, pb, pc, y0, z0, best);
                        }
                }
                return best < -1e29f ? std::numeric_limits<float>::quiet_NaN() : best * out;
            };
            // where on it: the flattest upright plate-sized patch near the model car's plate height (GT bodies keep a recess or
            // a flat panel for the plate: the Supra's in its bumper, the Esprit's between its lamps): heights from 25 cm below to
            // 20 cm above it every 1 cm, each a 5 x 5 grid of rays over the plate's face (to its edges: a lip over it counts), a plane x = a + b z fitted through them;
            // scored by how far the skin leaves the plane (curvature, steps), how far the plane leans from the model car's plate,
            // how far it is from the model car's height and how deep a recess it sits in. The fit page's up moves the result
            const float y0 = sp.from[1];
            float best_score = 1e30f, best_z = 0, best_a = 0, best_b = 0;
            for (int step = -25; step <= 20; ++step) {
                const float zc = sp.from[2] + 0.01f * static_cast<float>(step);
                float xs[25], zs[25];
                int n = 0;
                for (int j = -2; j <= 2 && n >= 0; ++j)
                    for (int i = -2; i <= 2; ++i) {
                        const float yy = y0 + from.half_w * 0.5f * static_cast<float>(i), zz = zc + from.half_h * 0.5f * static_cast<float>(j);
                        const float x = skin(yy, zz);
                        if (std::isnan(x)) { n = -1; break; }
                        xs[n] = x, zs[n] = zz, ++n;
                    }
                if (n != 25) continue;
                double mz = 0, mx = 0;
                for (int k = 0; k < 25; ++k) mz += zs[k], mx += xs[k];
                mz /= 25, mx /= 25;
                double szz = 0, szx = 0;
                for (int k = 0; k < 25; ++k) szz += (zs[k] - mz) * (zs[k] - mz), szx += (zs[k] - mz) * (xs[k] - mx);
                const float bb = szz > 0 ? static_cast<float>(szx / szz) : 0.0f, aa = static_cast<float>(mx - bb * mz);
                float dev = 0;
                for (int k = 0; k < 25; ++k) dev = std::max(dev, std::fabs(xs[k] - (aa + bb * zs[k])));
                float lean = native::exact::atan2(-bb * out, out) - sp.from_angle;
                while (lean > 3.14159265f) lean -= 6.2831853f;
                while (lean < -3.14159265f) lean += 6.2831853f;
                // a recess for it (the R34's, the 400R's in their bumpers): the skin just past its sides, top and bottom standing
                // out of its plane - the least of the four, up to 4 cm, counts for it
                float recess = 0.04f;
                const float ring[4][2] = {{-1.3f, 0}, {1.3f, 0}, {0, -1.5f}, {0, 1.5f}};
                for (const auto &r : ring) {
                    const float zz = zc + from.half_h * r[1], x = skin(y0 + from.half_w * r[0], zz);
                    recess = std::min(recess, std::isnan(x) ? 0.0f : (x - (aa + bb * zz)) * out);
                }
                recess = std::max(recess, 0.0f);
                const float score = 10.0f * dev + 0.5f * std::fabs(lean) + 0.3f * std::fabs(zc - sp.from[2]) - 3.0f * recess;
                if (score < best_score) best_score = score, best_z = zc, best_a = aa, best_b = bb;
            }
            if (best_score > 1e29f) {
                if (static int told = 0; told++ < 8) std::fprintf(stderr, "[gt3] car %d's %s plate: no body round its height (%.2f): hidden\n", g->type, front ? "front" : "rear", sp.from[2]);
                return false;
            }
            const float z0 = best_z + fv[0];
            // out past the skin under it (a bumper bulging round the middle showed through as a wedge: the Esprit's): the most
            // the skin stands out of the plane over the plate's face (9 x 5), then 3 mm
            float proud = 0;
            for (int j = -2; j <= 2; ++j)
                for (int i = -4; i <= 4; ++i) {
                    const float zz = z0 + from.half_h * 0.5f * static_cast<float>(j), x = skin(y0 + from.half_w * 0.25f * static_cast<float>(i), zz);
                    if (!std::isnan(x)) proud = std::max(proud, (x - (best_a + best_b * zz)) * out);
                }
            const float x0 = best_a + best_b * z0 + out * std::min(proud, 0.05f);
            // its slope there (the plane's), at most 35 degrees from the model car's plate, + the fit page's tilt (+ top out)
            constexpr float kMax = 35.0f * 3.14159265f / 180.0f;
            float turn = native::exact::atan2(-best_b * out, out) - sp.from_angle;
            while (turn > 3.14159265f) turn -= 6.2831853f;
            while (turn < -3.14159265f) turn += 6.2831853f;
            turn = std::clamp(turn, -kMax, kMax) + out * fv[2] * 3.14159265f / 180.0f;
            sp.angle = turn;
            const float facing = sp.from_angle + turn;
            sp.centre[0] = x0 + (0.003f + fv[1]) * native::exact::cos(facing), sp.centre[1] = y0, sp.centre[2] = z0 + (0.003f + fv[1]) * native::exact::sin(facing);
            sp.ok = true;
            if (static int told = 0; told++ < 80)
                std::fprintf(stderr, "[gt3] car %d's %s plate: HP2's at (%.3f, %.3f, %.3f) on the GT body (the model car's at (%.3f, %.3f, %.3f)), turned %+.1f deg, %.1f cm out for the skin, score %.3f\n",
                             g->type, front ? "front" : "rear", sp.centre[0], sp.centre[1], sp.centre[2], sp.from[0], sp.from[1], sp.from[2], turn * 180.0f / 3.14159265f,
                             100.0f * std::min(proud, 0.05f), best_score);
        }
    }
    if (!sp.ok) return why(4, "no place found for it");
    if (static const bool log = std::getenv("NFS_GT_PLATE_LOG") != nullptr; log)
        if (static int told = 0; told++ < 8)
            for (const ModelJob::Strip &st : job.strips)
                std::fprintf(stderr, "[gt3] plate of car %d (%s): strip flags %08X material %d drawn %d\n", g->type, part.c_str(), st.flags, st.material, st.drawn);
    // the car's own plate texture, in place of the model car's on every strip (its draw settings kept)
    if (g->plate_state == 0) {
        g->plate_state = read_plate(g->type, g->plate_rgba, g->plate_w, g->plate_h) ? 1 : -1;  // (a car not through ensure_loaded)
    }
    if (g->plate_state == 1) {
        // (car type, the model car's texture's ObjectId - not its address: object_id.hpp) -> ours
        static std::map<std::pair<std::int32_t, std::uint64_t>, TextureRef> ours;
        if (ours.size() > 1024) ours.clear();  // (the textures of cars gone: they would hold their GPU copies for good)
        for (ModelJob::Strip &s : job.strips) {
            // (the lead 2026-12-22, the car select: the Cizeta's, the Esprit's and the E 55's plates blank - their model cars' (the 360 Spider's, the
            // Speedster's, the Monaro's) plate texture not loaded there, so the strip had none and was skipped) a strip without one gets the plate as a
            // texture of its own: bilinear, clamped, its alpha the coverage (the Japanese plates' round corners)
            TextureRef &t = ours[{g->type, s.texture ? s.texture->oid.id : 0ull}];
            if (!t) {
                auto p = s.texture ? std::make_shared<PreparedTexture>(*s.texture) : std::make_shared<PreparedTexture>();
                p->image.width = g->plate_w, p->image.height = g->plate_h, p->image.rgba = g->plate_rgba;
                p->gpu_group = nullptr;
                if (!s.texture) p->clamp_s = p->clamp_t = true, p->alpha_test = true, p->linear = true, p->ok = true;
                t = p;
            }
            s.texture = t;
        }
    }
    // model point p -> R (p - from) + centre, R the turn about y (x-z plane) then the body's rake about pitch_x and its lowering
    const float a = -sp.angle;  // (R(t): (x, z) -> (c x + s z, -s x + c z) turns by -t in atan2(z, x))
    const float ca = native::exact::cos(a), sa = native::exact::sin(a), rc = native::exact::cos(g->body_pitch), rs = native::exact::sin(g->body_pitch);
    // R = rake * turn, both about y: one turn by (a + pitch)
    const float cb = ca * rc - sa * rs, sb = sa * rc + ca * rs;
    const float R[3][3] = {{cb, 0, sb}, {0, 1, 0}, {-sb, 0, cb}};
    float d[3];
    {
        // turn about the plate's centre: q = centre + Rt (p - from); then the rake / lowering of q
        // (with the plate's size: q = centre + R S (p - from), S = (1, scale_w, scale_h) along x, y across, z up)
        const float sf0 = sp.from[0], sf2 = sp.scale_h * sp.from[2];
        const float t0 = sp.centre[0] - (ca * sf0 + sa * sf2), t2 = sp.centre[2] - (-sa * sf0 + ca * sf2);
        d[0] = rc * t0 + rs * t2 + g->pitch_x * (1 - rc);
        d[1] = sp.centre[1] - sp.scale_w * sp.from[1];
        d[2] = -rs * t0 + rc * t2 + rs * g->pitch_x - g->body_lower;
    }
    Mat moved = matrix;
    for (int k = 0; k < 3; ++k)
        for (int c = 0; c < 3; ++c) {
            float v = 0;
            for (int j = 0; j < 3; ++j) v += R[j][k] * matrix[static_cast<std::size_t>(j * 4 + c)];
            moved[static_cast<std::size_t>(k * 4 + c)] = v * (k == 1 ? sp.scale_w : k == 2 ? sp.scale_h : 1.0f);
        }
    for (int c = 0; c < 3; ++c) {
        float v = matrix[static_cast<std::size_t>(12 + c)];
        for (int j = 0; j < 3; ++j) v += d[j] * matrix[static_cast<std::size_t>(j * 4 + c)];
        moved[static_cast<std::size_t>(12 + c)] = v;
    }
    job.matrix = moved;
    return true;
}

}  // namespace

// Car 67 at full detail at any distance (the lead, 2026-11-10: "disable car LODs for the player car"): its CarRenderInfo's
// lower-detail models (Body[1..3], Tires[1..2][front / rear]; Car +0x4B0, 0x930 bytes: Body at +0x40, Tires at +0xA0, an
// eModel 0x18: Solid +0x0C, its replacement texture table +0x10, count / instance +0x14 / +0x15) take the full-detail
// one's solid and textures each frame, so whatever level the game picks by distance draws level 0. Modern, the player's
// car 67, in a race; NFS_GT3_FULL_DETAIL=0: off.
// (the lead, 2026-11-11: "the shadow under the car is not long enough: stretch and extend it by the difference in body
// lengths of the donor car and the new geometry") NFS's fixed under-car shadow (CarRenderInfo::Render: ShadowTexture, a 4 x 4
// grid over the CarRenderInfo's AABBMin / AABBMax, +0x10 / +0x20, x and y) is sized by the model car's box: a GT car's box is
// stretched along its length by its body's length over the model car's body's (shadow_k), about its middle, in every
// CarRenderInfo of it (the player's car, the front end's cars). Its own values are kept per CarRenderInfo (written each
// frame, never stretched twice). Not the Porsche (the lead: leave it alone).
// (H93 item 8, the lead's R1s: a long black band along the car in the car select, on every GT car but the Porsche) per
// CarRenderInfo: the box its game wrote (base) and the one written here; a box that is not ours is the game's (a new car,
// or the game writing it again) and becomes the base. Before: a box was taken as a new base whenever it differed from
// the base and from this car's stretch - after switching from one GT car to another in the same CarRenderInfo the old
// car's STRETCHED box was taken as the base and stretched again, growing every switch (the band)
struct ShadowBox {
    std::uint32_t ri;
    float base[2], wrote[2];
};
std::vector<ShadowBox> g_shadow_boxes;
void stretch_shadow(std::uint32_t ri, const Car &c) {
    // (H90, a test: the lead's R1 2026-11-15 20:32, the R34's lower rims darkened, "the underbody shadow drawing over the
    // rim?") NFS_GT_NO_SHADOW=1: the roster imports' (rim_911) CarRenderInfo without its shadow textures (+0x35C
    // ShadowTexture, +0x360 ShadowRampTexture: CarRenderInfo::Render draws no shadow without them), to see if it is the shadow
    static const bool no_shadow = [] { const char *e = std::getenv("NFS_GT_NO_SHADOW"); return e && *e == '1'; }();
    if (no_shadow && ri && c.rim_911) {
        ps2::st32(ri + 0x35Cu, 0), ps2::st32(ri + 0x360u, 0);
        return;
    }
    if (!ri || c.type == kGt3 || !(c.shadow_k > 1.0f)) return;
    const std::uint32_t at_min = ri + 0x10u + 4u * static_cast<std::uint32_t>(c.len_axis), at_max = ri + 0x20u + 4u * static_cast<std::uint32_t>(c.len_axis);
    const float now_min = ldf(at_min), now_max = ldf(at_max);
    auto it = std::find_if(g_shadow_boxes.begin(), g_shadow_boxes.end(), [&](const ShadowBox &e) { return e.ri == ri; });
    if (it == g_shadow_boxes.end()) {
        if (g_shadow_boxes.size() > 32) g_shadow_boxes.erase(g_shadow_boxes.begin());
        g_shadow_boxes.push_back({ri, {now_min, now_max}, {now_min, now_max}}), it = g_shadow_boxes.end() - 1;
    } else if (now_min != it->wrote[0] || now_max != it->wrote[1]) {
        it->base[0] = now_min, it->base[1] = now_max;  // (the game's own box: a new car, or written again)
    }
    const float mid = (it->base[0] + it->base[1]) * 0.5f;
    const float want_min = mid + (it->base[0] - mid) * c.shadow_k, want_max = mid + (it->base[1] - mid) * c.shadow_k;
    it->wrote[0] = want_min, it->wrote[1] = want_max;
    std::uint32_t w;
    std::memcpy(&w, &want_min, 4), ps2::st32(at_min, w);
    std::memcpy(&w, &want_max, 4), ps2::st32(at_max, w);
}

// (H90) the live fit page (scripts/fit_server.py): NFS_GT_FIT (default ../../tuning/gt_fit.txt from the game's folder,
// tools/ps2-native-recomp), lines "<car type> <key> <value>", keys scale, height, tyre, track_front, track_rear,
// shift_front, shift_rear; read again within half a second of a change. A car whose values change is fitted again (its body,
// wheels and height made anew); its physics wheels (WheelInfo Position y) get track_* on top of its table's (kept per car:
// the tables are made again on reload). Roster imports (rim_911) only; the file is also their defaults: no page needed.
void reset_fit(Car &c) {
    c.mesh = nullptr, c.fit = Fit{}, c.wheel_scale = 0, c.axle_size[0] = c.axle_size[1] = 0, c.body_lower = 0;
    for (Wheel &w : c.wheels) w.mesh = nullptr;
    c.shifted.clear(), c.wheel_shifted[0].clear(), c.wheel_shifted[1].clear();
}
// (H95) the bodies' memory (textures and paint textures, RGBA), MB
namespace {
double body_mb(const Body &b) {
    double n = 0;
    for (const TextureRef &t : b.textures) n += t ? static_cast<double>(t->image.rgba.size()) : 0;
    for (const auto &list : b.paints)
        for (std::size_t k = 0; k < list.size() && k < b.textures.size(); ++k)
            if (list[k] != b.textures[k] && list[k]) n += static_cast<double>(list[k]->image.rgba.size());
    return n / 1048576.0;
}
}  // namespace

// a _LIGHTS.txt (the car viewer's Lights tab writes it): "on head|tail|fog|semi d o e n w c", "level semi 0.75", "head|tail|brake|reverse|fog|semi x y z"; k: the
// file's size and way round to the car's (a Gran Turismo 4 body in a GT3 car's place), 0: as it is
Car::Lights read_lights(const std::string &path, std::filesystem::file_time_type when, float scale) {
    Car::Lights l;
    l.has = true, l.when = when;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        char kind[16] = {};
        float x = 0, y = 0, z = 0;
        int on[6] = {0, 0, 1, 1, 1, 1};
        if (std::sscanf(line.c_str(), "on %15s %d %d %d %d %d %d", kind, &on[0], &on[1], &on[2], &on[3], &on[4], &on[5]) >= 6) {
            const std::string_view w = kind;
            const int row = w == "head" ? 0 : w == "tail" ? 1 : w == "fog" ? 2 : w == "semi" ? 3 : -1;
            for (int k = 0; row >= 0 && k < 6; ++k) l.on[row][k] = on[k] != 0;
        } else if (native::exact::scan(line.c_str(), "level semi %f", &x) == 1) {
            l.semi = std::clamp(x, 0.0f, 1.0f);
        } else if (native::exact::scan(line.c_str(), "%15s %f %f %f", kind, &x, &y, &z) == 4) {
            static const char *const kinds[] = {"head", "tail", "brake", "reverse", "fog", "semi"};
            if (scale != 0.0f) x *= -scale, y *= scale, z *= -scale;  // (as the body: read_body)
            for (int k = 0; k < 6; ++k)
                if (std::strcmp(kind, kinds[k]) == 0) l.lamps.push_back({k + 1, {x, y, z}});
        }
    }
    return l;
}

const char *lights_dir() {  // (tests: another folder than the lead's files)
    static const char *const dir = std::getenv("NFS_GT_LIGHTS_DIR");
    return dir;
}
void look_at_game_lights(std::int32_t type, GameCarLights &c) {
    std::error_code ec;
    const auto when = std::filesystem::last_write_time(c.path, ec);
    if (ec) {
        if (c.lights.has) c.lights = {}, ++g_lights_saved;
        return;
    }
    if (c.lights.has && when == c.lights.when) return;
    c.lights = read_lights(c.path, when, 0.0f), ++g_lights_saved;
    std::fprintf(stderr, "[gt3] car %d's lights from %s: %zu glints\n", type, c.path.c_str(), c.lights.lamps.size());
}
// a game car (or a police car of ours on its own game model) seen for the first time: its file looked for
void know_game_car(std::int32_t type) {
    if (type < 0 || car_of(type) || g_game_lights.count(type)) return;
    std::string code;
    if (const char *cop = native::cop_skins::police_car(type)) {
        code = std::string("nfs_cop_") + cop;
    } else {
        const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
        if (!array || type >= 64) return;
        for (std::uint32_t i = 0; i < 31; ++i) {  // (BaseModelName +0x20: the model's, and its light markers', so an NFS Edition has its base car's)
            const char ch = static_cast<char>(ps2::ld8(array + static_cast<std::uint32_t>(type) * 0x560u + 0x20u + i));
            if (!ch) break;
            code += ch;
        }
        if (code.empty()) return;
        code = "nfs_" + code;
    }
    GameCarLights &c = g_game_lights[type];
    const std::string folder = lights_dir() ? std::string(lights_dir()) + "/" : exports_dir() + "vanilla_lights/";
    std::error_code ec;
    if (const std::string road = "nfs_" + code.substr(std::min<std::size_t>(8, code.size())); code.rfind("nfs_cop_", 0) == 0 && !std::filesystem::exists(folder + code + "_LIGHTS.txt", ec))
        code = road;  // (a police car of ours without a file: its road car's, the same body)
    c.path = (lights_dir() ? std::string(lights_dir()) + "/" : exports_dir() + "vanilla_lights/") + code + "_LIGHTS.txt";
    look_at_game_lights(type, c);
}

// (the lead 2026-12-22: "make a tab for the workbench called plates that lets me edit plate placement") each loaded car's plates.txt read
// again when it changes: its plate places (Body::gt_plates, as read_body takes them) and the plates placed anew. A "hide" line needs the
// body loaded again (its parts are left out when it is read)
void poll_plates() {
    static int tick = 0;
    if (tick++ % 30) return;
    static const bool plates_on = [] { const char *e = std::getenv("NFS_GT_PLATES"); return !(e && *e == '0'); }();
    if (!plates_on) return;
    for (Car &c : g_cars) {
        if (!c.loaded) continue;
        const Gt4Body *g4 = gt4_body(c.type);
        const std::string path = exports_dir() + (g4 ? g4->id : c.id) + "/plates.txt";
        std::error_code ec;
        const auto when = std::filesystem::last_write_time(path, ec);
        if (ec || when == c.plates_when) continue;
        c.plates_when = when;
        std::ifstream f(path);
        std::string kind;
        std::vector<std::array<float, 8>> plates;
        while (f >> kind) {
            if (kind == "hide") {
                int t;
                f >> t;
            } else if (kind == "plate") {
                std::array<float, 8> q{};
                for (float &v : q) f >> v;
                if (!f) break;
                if (g4) q[0] *= -g4->k, q[1] *= g4->k, q[2] *= -g4->k, q[3] = -q[3], q[5] = -q[5], q[6] *= g4->k, q[7] *= g4->k;
                plates.push_back(q);
            } else break;
        }
        c.body.gt_plates = std::move(plates);
        for (Car::PlateSpot &sp : c.plate_spot) sp = Car::PlateSpot{};
        std::fprintf(stderr, "[gt3] car %d's plates from %s: %zu places\n", c.type, path.c_str(), c.body.gt_plates.size());
    }
}

// one of our cars' lights file looked at: read when new or changed, dropped when taken away
namespace {
void look_at_car_lights(Car &c) {
    const char *const dir = lights_dir();
    const Gt4Body *g4 = gt4_body(c.type);
    const std::string id = g4 ? g4->id : c.id, path = (dir ? std::string(dir) + "/" : exports_dir() + id + "/") + id + "_LIGHTS.txt";
    std::error_code ec;
    const auto when = std::filesystem::last_write_time(path, ec);
    if (ec) {
        if (c.lights.has) c.lights = {}, ++g_lights_saved;  // (taken away: the game's own again)
        return;
    }
    if (c.lights.has && when == c.lights.when) return;
    Car::Lights l = read_lights(path, when, g4 ? g4->k : 0.0f);
    c.lights = std::move(l), ++g_lights_saved;
    std::fprintf(stderr, "[gt3] car %d's lights from %s: %zu glints\n", c.type, path.c_str(), c.lights.lamps.size());
}
}  // namespace
void poll_lights() {
    static int tick = 0;
    if (tick++ % 30) return;
    for (auto &[type, c] : g_game_lights) look_at_game_lights(type, c);
    for (Car &c : g_cars)
        if (c.loaded) look_at_car_lights(c);
}

// (the car viewer's Snow tab) the snow painted on our cars: each loaded car's file and how its body was fitted - the model's (forward, left, up) metres back to the file's
// (a GT4 body in a GT3 car's place was turned round and scaled by read_body: the file's forward is the other way)
void poll_snow() {
    if (!native::car_snow::look_now()) return;
    static const char *const dir = std::getenv("NFS_GT_SNOW_DIR");  // (tests: another folder than the lead's files)
    std::vector<native::car_snow::Ours> ours;
    const std::string automatic = dir ? std::string(dir) + "/auto/" : exports_dir() + "auto_snow/";
    for (const Car &c : g_cars) {
        if (!c.loaded || !c.mesh || c.len_axis != 0 || c.fit.scale <= 0) continue;
        const Gt4Body *g4 = gt4_body(c.type);
        const std::string id = g4 ? g4->id : c.id;
        const float turn = g4 ? -g4->k : 1.0f, up = g4 ? g4->k : 1.0f, way = c.fit.f[0] / c.fit.scale;
        ours.push_back({c.type, (dir ? std::string(dir) + "/" : exports_dir() + id + "/") + id + "_SNOW.bin", automatic + id + "_SNOW.bin", {way / turn, way / turn, 1.0f / c.fit.scale / up},
                        {(c.fit.mid_f - way * c.fit.off[0]) / turn, (c.fit.mid_l - way * c.fit.off[1]) / turn, (c.fit.bottom - c.fit.off[2] / c.fit.scale) / up}});
    }
    native::car_snow::look(dir ? dir : exports_dir() + "vanilla_snow", automatic, ours);
}

void poll_fit() {
    static std::filesystem::file_time_type seen{};
    static int tick = 0;
    if (tick++ % 30) return;
    const char *e = std::getenv("NFS_GT_FIT");
    const std::string path = e ? e : native::paths::data("tuning/gt_fit.txt");
    std::error_code ec;
    const auto when = std::filesystem::last_write_time(path, ec);
    if (!ec && when != seen) {
        seen = when;
        std::map<std::int32_t, std::array<float, 8>> v, plates;
        // (step 4) the plates' (plate_part): front then rear - up, out (m), tilt (degrees), off (1)
        const char *const plate_keys[8] = {"plate_front_up", "plate_front_out", "plate_front_tilt", "plate_front_off",
                                           "plate_rear_up", "plate_rear_out", "plate_rear_tilt", "plate_rear_off"};
        std::ifstream f(path);
        std::string line;
        const char *const keys[8] = {"scale", "height", "tyre", "track_front", "track_rear", "shift_front", "shift_rear", "rake"};
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            int type = 0;
            char key[32] = {};
            float value = 0;
            if (native::exact::scan(line.c_str(), "%d %31s %f", &type, key, &value) != 3) continue;
            auto it = v.find(type);
            if (it == v.end()) it = v.emplace(type, std::array<float, 8>{1, 0, 1, 0, 0, 0, 0, 0}).first;
            for (int k = 0; k < 8; ++k)
                if (std::strcmp(key, keys[k]) == 0) it->second[static_cast<std::size_t>(k)] = value;
            for (int k = 0; k < 8; ++k)
                if (std::strcmp(key, plate_keys[k]) == 0) plates[type][static_cast<std::size_t>(k)] = value;
        }
        for (Car &c : g_cars) {
            const auto pl = plates.find(c.type);
            c.plate_fit = pl != plates.end() ? pl->second : std::array<float, 8>{};
        }
        for (Car &c : g_cars) {
            if (!c.rim_911) continue;
            const auto it = v.find(c.type);
            const std::array<float, 8> a = it != v.end() ? it->second : std::array<float, 8>{1, 0, 1, 0, 0, 0, 0, 0};
            const std::array<float, 8> now = {c.fit_scale, c.fit_height, c.fit_tyre, c.fit_track[0], c.fit_track[1], c.fit_shift[0], c.fit_shift[1], c.fit_pitch};
            if (a == now) continue;
            c.fit_scale = a[0], c.fit_height = a[1], c.fit_tyre = a[2], c.fit_track[0] = a[3], c.fit_track[1] = a[4], c.fit_shift[0] = a[5], c.fit_shift[1] = a[6], c.fit_pitch = a[7];
            reset_fit(c);
            std::fprintf(stderr, "[gt3] car %d fitted again from %s: scale %.3f, height %+.3f, tyre %.3f, track %+.3f / %+.3f, shift %+.3f / %+.3f\n", c.type,
                         path.c_str(), a[0], a[1], a[2], a[3], a[4], a[5], a[6]);
        }
    }
    // the physics track (every 30 frames is enough: the tables only change on load)
    const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
    if (array < 0x100000u || array >= 0x8000000u) return;
    for (Car &c : g_cars) {
        if (!c.rim_911) continue;
        for (std::uint32_t w = 0; w < 4; ++w) {
            const std::uint32_t at = array + static_cast<std::uint32_t>(c.type) * 0x560u + 0x120u + w * 0x20u + 4u;
            const float cur = ldf(at);
            if (cur != c.phys_applied[w]) c.phys_y[w] = cur;  // (the table's own: a reload)
            const float want = c.phys_y[w] + (c.phys_y[w] > 0 ? 1.0f : -1.0f) * c.fit_track[w < 2 ? 0 : 1];
            if (want != cur) {
                std::uint32_t bits;
                std::memcpy(&bits, &want, 4);
                ps2::st32(at, bits);
            }
            c.phys_applied[w] = want;
        }
    }
}

// (H95) the car select's cars round the cursor (the current first): read ahead by the loader thread; bodies far from it
// and not drawn for 5 s dropped while all of them pass kBodyBudget MB (each is read again when it comes back)
// (H153: 500, 1500 before - decoded, and as much again on the GPU; 16 different cars are ~350 MB, one read again is 40-100 ms
// on the loader thread)
constexpr double kBodyBudget = 500.0;
std::atomic<double> g_bodies_mb{0};  // (the memory log's)
double bodies_mb() { return g_bodies_mb.load(std::memory_order_relaxed); }
void prefetch(const std::vector<std::int32_t> &near) {
    if (!on()) return;
    bool added = false;
    {
        std::lock_guard<std::mutex> hold(g_loader.m);
        if (!g_loader.started) g_loader.started = true, std::thread(loader_thread).detach();
        for (const std::int32_t t : near) {
            const Car *c = car_of(t);
            if (!c || c->tried || t == g_loader.reading || g_loader.ready.count(t) ||
                std::find(g_loader.queue.begin(), g_loader.queue.end(), t) != g_loader.queue.end())
                continue;
            g_loader.queue.push_back(t), added = true;
        }
        // (H95) their rims too: the default GT4 rim and the one chosen in the Customize screen (the Zonda Race's rims were
        // a 70 ms frame at its first show)
        for (const std::int32_t t : near) {
            const Car *c = car_of(t);
            std::vector<std::string> ids;
            if (c && *c->rim) ids.push_back(c->rim);
            if (const std::string *chosen = native::customize::chosen_rim(t); chosen && chosen->rfind("gt4:", 0) == 0)
                ids.push_back(chosen->substr(4, chosen->find('@') == std::string::npos ? std::string::npos : chosen->find('@') - 4));
            for (const std::string &id : ids) {
                bool known = id == g_loader.reading_rim || g_loader.ready_rims.count(id) ||
                             std::find(g_loader.rims.begin(), g_loader.rims.end(), id) != g_loader.rims.end();
                for (const auto &r : g_rim_files) known = known || r->id == id;
                if (!known) g_loader.rims.push_back(id), added = true;
            }
        }
    }
    if (added) g_loader.cv.notify_one();
    static int tick = 0;
    if (tick++ % 60) return;
    double total = 0;
    for (const Car &c : g_cars)
        if (c.loaded) total += body_mb(c.body);
    {
        std::lock_guard<std::mutex> hold(g_loader.m);
        for (const auto &[t, l] : g_loader.ready) total += body_mb(l->body);
    }
    g_bodies_mb.store(total, std::memory_order_relaxed);
    if (total <= kBodyBudget) return;
    const std::uint64_t now = ps2::frame_count();
    for (Car &c : g_cars) {
        if (total <= kBodyBudget) break;
        if (!c.loaded || std::find(near.begin(), near.end(), c.type) != near.end() || (c.car_frame != ~0ull && now - c.car_frame < 300)) continue;
        const double mb = body_mb(c.body);
        c.body = Body{}, c.loaded = false, c.tried = false;
        reset_fit(c);
        total -= mb;
        std::fprintf(stderr, "[gt3] car %d's body dropped (%.0f MB; bodies %.0f MB over %.0f)\n", c.type, mb, total, kBodyBudget);
    }
}

void prefetch_rims(const std::vector<std::string> &ids) {
    if (!on()) return;
    bool added = false;
    {
        std::lock_guard<std::mutex> hold(g_loader.m);
        if (!g_loader.started) g_loader.started = true, std::thread(loader_thread).detach();
        for (const std::string &id : ids) {
            bool known = id.empty() || id == g_loader.reading_rim || g_loader.ready_rims.count(id) ||
                         std::find(g_loader.rims.begin(), g_loader.rims.end(), id) != g_loader.rims.end();
            for (const auto &r : g_rim_files) known = known || r->id == id;
            if (!known) g_loader.rims.push_back(id), added = true;
        }
    }
    if (added) g_loader.cv.notify_one();
}

// (the lead 2026-11-18: "the E 55's six headlights ... all lamps lit") a GT4 car's light flares topped up to GT4's lamp table:
// per side, as many head flares (type 0) as GT4 has head lamps and brake flares (type 2) as it has brake lamps (off the
// middle); each new one a copy of the car's own flare of that type on that side, in a slot of the game's eLightFlareSlotPool
// (bOMalloc: CarRenderInfo's destructor gives it back there; Modern raises the pool, modern_memory.cpp), linked at the end
// of the CarRenderInfo's LightFlareList (+0x368) as CreateCarLightFlares links its own. place_flares then puts every one at
// its lamp. Once a CarRenderInfo (again when its list changes: another car in it). On the game thread (eDisplayFrame).
void add_lamp_flares(std::uint32_t ri, std::int32_t type) {
    static std::map<std::uint32_t, std::uint32_t> done;  // CarRenderInfo -> its flare count once topped up
    static int saves = 0;
    if (saves != g_lights_saved) saves = g_lights_saved, done.clear();  // (the Lights tab: maybe more lights now)
    Car *gc = car_of(type);
    const Car::Lights *own = own_lights(type);
    if (!ri || (gc ? lamp_table(*gc).empty() || !gc->mesh : !own)) return;
    const std::uint32_t list = ri + 0x368u;
    std::uint32_t count = 0, node = ps2::ld32(list);
    int have[2][3] = {{0, 0, 0}, {0, 0, 0}};  // [side][type]
    std::uint32_t model[2][3] = {{0, 0, 0}, {0, 0, 0}};
    for (int guard = 0; node && node != list && guard < 64; ++guard, node = ps2::ld32(node), ++count) {
        const int t = ps2::ld8(node + 0xDu);
        const float y = std::bit_cast<float>(ps2::ld32(node + 0x34u));
        if (t > 1 || own_kind(node) || (t != 0 && std::fabs(y) < 0.15f)) continue;  // (head glow 0, brake 1 off the middle)
        ++have[y >= 0 ? 1 : 0][t], model[y >= 0 ? 1 : 0][t] = node;
    }
    if (auto it = done.find(ri); it != done.end() && it->second == count) return;
    if (own) {  // (his file) as many flares of each kind and side as it has lights
        Placed at;
        if (gc) {
            const Fit &f_ = gc->fit;
            for (const auto &[k, p] : own->lamps) {
                const float gl = -p[0] - f_.mid_l, gf = -p[2] - f_.mid_f, gu = p[1] - f_.bottom;
                std::array<float, 3> q;
                for (int c = 0; c < 3; ++c) q[static_cast<std::size_t>(c)] = f_.off[c] + f_.scale * (f_.f[c] * gf + f_.u[c] * gu + f_.l[c] * gl);
                at.push_back({k, q});
            }
        } else {
            at = game_car_lamps(*own);
        }
        const OwnLamps lamps = own_lamps(at);
        std::size_t got[5][3] = {};
        node = ps2::ld32(list);
        for (int guard = 0; node && node != list && guard < 64; ++guard, node = ps2::ld32(node))
            if (const int group = own_group(node); group >= 0) ++got[group][own_side(group, std::bit_cast<float>(ps2::ld32(node + 0x34u)))];
        // (a flare's NameHash is what Render gives its light by: [head, rear, reverse][right, left, middle]; a fog or semi light goes out with its side's headlight)
        constexpr std::uint32_t kHash[3][3] = {{0x4AE7F96Fu, 0xACEC665Cu, 0x4AE7F96Fu}, {0x5F09C5E2u, 0x7EFCF06Fu, 0x34970013u}, {0x944E5339u, 0xBEA9AEE6u, 0x944E5339u}};
        int added = 0;
        const std::uint32_t pool = ps2::ld32(game::eLightFlareSlotPool);
        for (std::uint32_t gr = 0; gr < 5 && pool; ++gr)
            for (std::uint32_t sd = 0; sd < 3; ++sd)
                for (std::size_t n = got[gr][sd]; n < lamps[gr][sd].size() && count < 60; ++n) {
                    std::uint32_t fl;
                    {
                        ps2::Cpu &cpu = ps2::g_cpu;
                        const ps2::Cpu saved = cpu;
                        {
                            ps2::NoUnwind hold;
                            cpu.r[4].sd[0] = static_cast<std::int32_t>(pool);
                            ps2::call(cpu, game::bOMalloc, 32);
                            fl = cpu.r[2].w[0];
                        }
                        cpu = saved;
                    }
                    if (!fl) break;
                    // as CreateCarLightFlares fills one; Name: the kind, 'A' ours; Direction: where its glow is seen from (forward, a fog light 19 degrees out; back)
                    const std::uint32_t t = gr > 2 ? 0u : gr;
                    for (std::uint32_t q = 8; q < 0x50u; q += 4) ps2::st32(fl + q, 0);
                    ps2::st32(fl + 8u, kHash[t][sd]), ps2::st8(fl + 0xCu, 1), ps2::st8(fl + 0xDu, static_cast<std::uint8_t>(t));
                    ps2::st8(fl + 0x10u, gr == 3 ? 'F' : gr == 4 ? 'S' : ' '), ps2::st8(fl + 0x11u, 'A');
                    const float out = gr == 3 ? (sd == 1 ? kFogOut : -kFogOut) : 0.0f;
                    ps2::st32(fl + 0x40u, std::bit_cast<std::uint32_t>(gr == 1 || gr == 2 ? -1.0f : native::exact::cos(out)));
                    ps2::st32(fl + 0x44u, std::bit_cast<std::uint32_t>(native::exact::sin(out)));
                    put_flare(fl, lamps[gr][sd][n].at);
                    const std::uint32_t prev = ps2::ld32(list + 4u);
                    ps2::st32(prev, fl), ps2::st32(list + 4u, fl), ps2::st32(fl, list), ps2::st32(fl + 4u, prev);
                    ++added, ++count;
                }
        done[ri] = count;
        if (added) std::fprintf(stderr, "[gt3] car %d: %d light flares added for the lights of its _LIGHTS.txt\n", type, added);
        return;
    }
    // GT4's lamps per side, fitted (the sides as place_flares sees them)
    int need[2][3] = {{0, 0, 0}, {0, 0, 0}};
    const Fit &ft = gc->fit;
    for (const auto &[k, p] : lamp_table(*gc)) {
        if (k != 1 && k != 3) continue;
        const float gl = -p[0] - ft.mid_l, gf = -p[2] - ft.mid_f, gu = p[1] - ft.bottom;
        const float y = ft.off[1] + ft.scale * (ft.f[1] * gf + ft.u[1] * gu + ft.l[1] * gl);
        if (k == 1 && !head_table()) {
            // (2026-11-27: one head glow a side; 2026-12-13, the lead: one at EACH main head lamp - place_flares' rule, by the
            // table's own heights / distances: the side's head lamps within 8 cm of its highest's height on a pass-list body,
            // within 15 cm of it else)
            if (std::getenv("NFS_GT_HEAD_ONE") || std::getenv("NFS_GT_HEAD_PARTS")) continue;
            const std::array<float, 3> *top = nullptr;
            const auto side_of = [&](const std::array<float, 3> &q) {
                return ft.off[1] + ft.scale * (ft.f[1] * (-q[2] - ft.mid_f) + ft.u[1] * (q[1] - ft.bottom) + ft.l[1] * (-q[0] - ft.mid_l)) >= 0;
            };
            for (const auto &[k2, q] : lamp_table(*gc))
                if (k2 == 1 && side_of(q) == (y >= 0) && (!top || q[1] > (*top)[1])) top = &q;
            if (!top || !(lamp_eyes(*gc) ? true : gc->body.gtcar ? (*top)[1] - p[1] < 0.08f / ft.scale : native::exact::hypot(p[0] - (*top)[0], p[1] - (*top)[1], p[2] - (*top)[2]) < 0.16f)) continue;
        }
        if (k != 1 && std::fabs(y) < 0.15f) continue;
        ++need[y >= 0 ? 1 : 0][k == 1 ? 0 : 1];  // (head lamps: type 0; brake lamps: type 1, the brake flares)
    }
    const std::uint32_t pool = ps2::ld32(game::eLightFlareSlotPool);
    int added = 0;
    for (int side = 0; side < 2 && pool; ++side)
        for (const int t : {0, 1})
            for (int n = have[side][t]; n < need[side][t] && model[side][t]; ++n) {
                std::uint32_t fl;
                {
                    ps2::Cpu &cpu = ps2::g_cpu;
                    const ps2::Cpu saved = cpu;
                    {
                        ps2::NoUnwind hold;
                        cpu.r[4].sd[0] = static_cast<std::int32_t>(pool);
                        ps2::call(cpu, game::bOMalloc, 32);
                        fl = cpu.r[2].w[0];
                    }
                    cpu = saved;
                }
                if (!fl) break;
                for (std::uint32_t q = 0; q < 0x50u; q += 4) ps2::st32(fl + q, ps2::ld32(model[side][t] + q));
                const std::uint32_t prev = ps2::ld32(list + 4u);
                ps2::st32(prev, fl), ps2::st32(list + 4u, fl), ps2::st32(fl, list), ps2::st32(fl + 4u, prev);
                ++added, ++count;
            }
    done[ri] = count;
    if (static int told = 0; added && told++ < 24)
        std::fprintf(stderr, "[gt3] car %d: %d light flares added for GT4's lamps (head %d + %d, brake %d + %d wanted; it had %d + %d, %d + %d)\n", type, added,
                     need[0][0], need[1][0], need[0][2], need[1][2], have[0][0], have[1][0], have[0][2], have[1][2]);
}

// (the lead 2026-11-18: "make the lights on for all cars in the car select, i mean all") NFS's own switch ForceHeadlightsOn
// (CarRenderInfo::UpdateLightStateTextures: head and brake lamps lit, every car's) set while the front end shows its cars,
// in Modern mode; the game's value again in a race (NFS_CARSELECT_LIGHTS=0: off)
void car_select_lamps() {
    static const bool on_env = [] { const char *e = std::getenv("NFS_CARSELECT_LIGHTS"); return !(e && *e == '0'); }();
    static bool wrote = false;
    static std::uint32_t was = 0;
    const bool want = on_env && native::modern_mode::on() && !ps2::ld32(game::InGameFlag);
    if (want && !wrote) was = ps2::ld32(game::ForceHeadlightsOn), wrote = true;
    if (want) ps2::st32(game::ForceHeadlightsOn, 1);
    else if (wrote) ps2::st32(game::ForceHeadlightsOn, was), wrote = false;
}

// (the lead 2026-11-18: "add the NFS light source respectively, in their passive state, not the active brake press or horn
// press state", in the car select) RenderFrontEndCar(CarRenderInfo *, ...): CarRenderInfo::Render lights each flare type by
// its state - head glow 0.75 and brake lamps 0.7 at night (CurrentTrackInfo +0x44 2 / 3), + 1 with the lights / brakes; the
// car select is no night race, so its tail lamps had no glow. Each front-end car drawn as on an evening race: CurrentTrackInfo
// +0x44 2 for the one call (the real one put back after; a TrackInfo of our own when there is none). Modern only;
// NFS_CARSELECT_LIGHTS=0: off
bool render_front_end_car(ps2::Cpu &c) {
    static bool reentry = false;
    if (!reentry) native::lan_lobby_cars::aim_reflection(c, c.r[6].w[0]);  // (the LAN lobby's cars: each its own reflection aim)
    static const bool on_env = [] { const char *e = std::getenv("NFS_CARSELECT_LIGHTS"); return !(e && *e == '0'); }();
    if (reentry || !on_env || !native::modern_mode::on()) return false;
    static std::uint32_t own = 0;  // (a zeroed TrackInfo-sized block: only +0x44 is read here)
    const std::uint32_t was = ps2::ld32(game::CurrentTrackInfo);
    std::uint32_t info = was;
    if (!info) {
        if (!own) {
            const ps2::Cpu saved = c;
            {
                ps2::NoUnwind hold;
                c.r[4].sd[0] = 0x400, c.r[5].sd[0] = static_cast<std::int32_t>(game::DebugString), c.r[6].sd[0] = 0, c.r[7].sd[0] = 0x10;
                ps2::call(c, game::bMalloc, 32);
                own = c.r[2].w[0];
            }
            c = saved;
            if (own)
                for (std::uint32_t k = 0; k < 0x400u; k += 4) ps2::st32(own + k, 0);
        }
        info = own;
        if (!info) return false;
        ps2::st32(game::CurrentTrackInfo, info);
    }
    const std::uint16_t old_time = ps2::ld16(info + 0x44u);
    ps2::st16(info + 0x44u, 2);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::RenderFrontEndCar, 32);
        reentry = false;
    }
    c.r[31] = ra;
    ps2::st16(info + 0x44u, old_time);
    ps2::st32(game::CurrentTrackInfo, was);
    return true;
}

void frame() {
    car_select_lamps();
    if (native::modern_mode::on()) {  // (cop_skins.cpp) the police cars we make: their roof lights' flares
        if (ps2::ld32(game::InGameFlag)) {
            for (const RaceCar &rc : race_cars())
                if (rc.type >= 64) native::cop_skins::lights(rc.ri, rc.type);
        } else {
            const std::uint32_t head = game::FrontEndRenderingCarList;
            std::uint32_t node = ps2::ld32(head);
            for (int k = 0; node && node != head && k < 16; node = ps2::ld32(node), ++k)
                if (const std::int32_t t = static_cast<std::int32_t>(ps2::ld32(node + 0xCu)); t >= 64) native::cop_skins::lights(ps2::ld32(node + 8u), t);
        }
    }
    if (on()) {  // (the light sources) every GT4 car's flares topped up to its lamps: the race's cars, the front end's 3D cars
        if (ps2::ld32(game::InGameFlag)) {
            for (const RaceCar &rc : race_cars()) know_game_car(rc.type), add_lamp_flares(rc.ri, rc.type);
        } else {
            const std::uint32_t head = game::FrontEndRenderingCarList;
            std::uint32_t node = ps2::ld32(head);
            for (int k = 0; node && node != head && k < 16; node = ps2::ld32(node), ++k)
                know_game_car(static_cast<std::int32_t>(ps2::ld32(node + 0xCu))), add_lamp_flares(ps2::ld32(node + 8u), static_cast<std::int32_t>(ps2::ld32(node + 0xCu)));
        }
    }
    if (on()) poll_fit(), poll_lights(), poll_plates(), poll_snow();
    // (the shadow) every GT car's CarRenderInfo this frame: the player's in a race, the front end's 3D cars
    if (on()) {
        if (ps2::ld32(game::InGameFlag)) {
            // (2026-11-18) every race car's (AI racers in GT cars); their bodies read ahead by the loader thread
            std::vector<std::int32_t> types;
            for (const RaceCar &rc : race_cars())
                if (const Car *c = car_of(rc.type)) {
                    stretch_shadow(rc.ri, *c);
                    if (std::find(types.begin(), types.end(), rc.type) == types.end()) types.push_back(rc.type);
                }
            if (!types.empty()) prefetch(types);
        } else {
            const std::uint32_t head = game::FrontEndRenderingCarList;
            std::uint32_t node = ps2::ld32(head);
            for (int k = 0; node && node != head && k < 16; node = ps2::ld32(node), ++k)
                if (const Car *c = car_of(static_cast<std::int32_t>(ps2::ld32(node + 0xCu)))) stretch_shadow(ps2::ld32(node + 8u), *c);
        }
    }
    // (H90) no driver drawn in the player's car of a no_driver car: Car::DriverRenderingEnabled (+0x4AC; read only by
    // CarRenderInfo::Render and the replay's snapshot; Modern mode's new cars only)
    if (on() && ps2::ld32(game::InGameFlag)) {
        for (const RaceCar &rc : race_cars())  // (2026-11-18: every race car's)
            if (const Car *c = car_of(rc.type))
                if (c->no_driver && ps2::ld32(rc.car + 0x4ACu)) ps2::st32(rc.car + 0x4ACu, 0);
    }
    // (car 68) the driver as low as the body: the car's entry's DriverRenderingOffset z = its model car's - the body's lowering
    // (written each frame: the tables are made again from the game's when they reload)
    if (on()) {
        const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
        if (array >= 0x100000u && array < 0x8000000u)
            for (const Car &c : g_cars)
                if (c.driver_model >= 0 && c.wheels[0].mesh) {
                    const std::uint32_t from = array + static_cast<std::uint32_t>(c.driver_model) * 0x560u + 0xF8u;
                    const float z = ldf(from) - c.body_lower;
                    std::uint32_t w;
                    std::memcpy(&w, &z, 4);
                    ps2::st32(array + static_cast<std::uint32_t>(c.type) * 0x560u + 0xF8u, w);
                }
    }
    static const bool on_env = [] { const char *e = std::getenv("NFS_GT3_FULL_DETAIL"); return !(e && *e == '0'); }();
    // (the lead, 2026-11-19: "make the game use high quality car models even after the said car has travelled a far distance
    // from the player car") every race car's, not only the GT ones: Modern, NFS_CAR_FULL_DETAIL=1 on (GT cars keep theirs).
    // OFF by default: the lead's run 2026-11-19 22:32 - damage broken (the damageable body copies share these eModels) and the
    // game thread's car drawing 3 -> 11-13 ms a frame in a 16-car race (eEndStrip 4-7 ms: far cars drawn the full way)
    static const bool all_env = [] { const char *e = std::getenv("NFS_CAR_FULL_DETAIL"); return e && *e == '1'; }();
    const bool gt_cars = on_env && on(), all_cars = all_env && native::modern_mode::on();
    if (!(gt_cars || all_cars) || !ps2::ld32(game::InGameFlag)) return;
    const auto copy_model = [](std::uint32_t to, std::uint32_t from) {
        if (!ps2::ld32(from + 0x0Cu) || !ps2::ld32(to + 0x0Cu)) return;  // (a level the car does not have stays empty)
        ps2::st32(to + 0x0Cu, ps2::ld32(from + 0x0Cu)), ps2::st32(to + 0x10u, ps2::ld32(from + 0x10u)), ps2::st32(to + 0x14u, ps2::ld32(from + 0x14u));
    };
    for (const RaceCar &rc : race_cars()) {  // (2026-11-18: every race car in a GT car, not only the player's)
        const std::uint32_t ri = rc.ri;
        if (!ri || !(all_cars || (gt_cars && car_of(rc.type)))) continue;
        for (std::uint32_t l = 1; l < 4; ++l) copy_model(ri + 0x40u + l * 0x18u, ri + 0x40u);
        for (std::uint32_t l = 1; l < 3; ++l)
            for (std::uint32_t k = 0; k < 2; ++k) copy_model(ri + 0xA0u + (l * 2u + k) * 0x18u, ri + 0xA0u + k * 0x18u);
    }
}

bool head_lights_dark() { return g_dark_head; }
bool tail_lights_own() { return g_own_tail; }
// a game car's tail lamps, lights on, the pedal up: the unlit texture drawn now and the lit one (NameHashes: UsedTextureInfos ReplaceBrakelightHash[0], [1]). The
// release keeps the unlit one on at night (0x120130: lit only with the pedal over 0.05)
bool tail_dim(std::uint32_t model, std::uint32_t *unlit, std::uint32_t *lit) {
    if (!g_tail_lit || tail_dim_share() <= 0.0f) return false;
    for (std::uint32_t k = 0; k < 4 && model >= 0x40u + 0x18u * k; ++k) {
        const std::uint32_t ri = model - 0x40u - 0x18u * k, used = ri + 0x2B0u, table = ri + 0x560u;
        const std::uint32_t brake = ps2::ld32(used + 0x58u);
        if (!brake || ps2::ld32(table + 10u * 0x1Cu) != brake || ps2::ld32(table + 8u * 0x1Cu) != ps2::ld32(used + 0x50u)) continue;
        *unlit = ps2::ld32(used + 0x88u), *lit = ps2::ld32(used + 0x8Cu);
        return *unlit && *lit && *unlit != *lit;
    }
    return false;
}
float tail_dim_level() { return tail_dim_share(); }
float extra_light(char kind) { return kind == 'F' ? (g_own_fog ? kFogLevel : 0.0f) : kind == 'S' ? (g_own_semi ? g_own_semi_level : 0.0f) : -1.0f; }
float fog_light_out() { return kFogOut; }

void before_damage(std::uint32_t solid) {
    const std::uint32_t name = guest::eSolid{solid}.NameHash();
    {
        std::lock_guard<std::mutex> hold(g_rest_lock);
        if (g_rest.count(name)) return;
    }
    auto m = std::make_shared<const SolidMesh>(decode_solid(guest::eSolid{solid}));
    std::lock_guard<std::mutex> hold(g_rest_lock);
    g_rest.emplace(name, std::move(m));
}

void set_scratches(TextureRef t) { g_scratches = std::move(t); }

bool paint_colour(int paint, std::uint32_t *rgb) { return paint_colour(kGt3, paint, rgb); }

bool tail_end(std::int32_t car_type, float &x) {
    static std::unordered_map<std::int32_t, std::pair<const void *, float>> known;
    for (const Car &c : g_cars) {
        if (c.type != car_type || !c.mesh) continue;
        auto &k = known[car_type];
        if (k.first != c.mesh.get()) {
            float end = 1e9f;
            for (const Prim &p : c.body.prims)
                for (std::size_t i = 0; i + 2 < p.v.size(); i += 12) {
                    float q[3];
                    c.fit.point(&p.v[i], q);
                    end = std::min(end, q[0]);
                }
            k = {c.mesh.get(), end};
        }
        if (k.second > -1.2f || k.second < -4.0f) return false;
        x = k.second;
        return true;
    }
    return false;
}

bool exhausts(std::int32_t car_type, std::vector<std::array<float, 6>> &out) {
    for (const Car &c : g_cars) {
        if (c.type != car_type || !c.mesh || c.body.exhausts.empty()) continue;
        const Fit &ft = c.fit;
        const float rc = native::exact::cos(c.body_pitch), rs = native::exact::sin(c.body_pitch);
        out.clear();
        for (const std::array<float, 6> &e : c.body.exhausts) {  // (as the lamp table's points)
            const float gf = -e[2] - ft.mid_f, gu = e[1] - ft.bottom, gl = -e[0] - ft.mid_l;
            std::array<float, 6> q{};
            for (std::size_t i = 0; i < 3; ++i) {
                q[i] = ft.off[i] + ft.scale * (ft.f[i] * gf + ft.u[i] * gu + ft.l[i] * gl);
                q[3 + i] = ft.f[i] * -e[5] + ft.u[i] * e[4] + ft.l[i] * -e[3];
            }
            const float x = q[0], z = q[2];
            q[0] = rc * x + rs * z + c.pitch_x * (1 - rc);
            q[2] = -rs * x + rc * z + rs * c.pitch_x - c.body_lower;
            out.push_back(q);
        }
        return true;
    }
    return false;
}

const char *default_rim(std::int32_t car_type) {
    const Car *c = car_of(car_type);
    return c ? c->rim : nullptr;
}

// (H86) per car: the Porsche's as before, the Zonda's (its Orient Red, gt3_repaint.py) the same way
bool paint_colour(std::int32_t car_type, int paint, std::uint32_t *rgb) {
    g = car_of(car_type);
    if (!g) return false;
    if (!ensure_loaded() || g->body.paints.size() < 2 || paint < 0 || paint >= static_cast<int>(g->body.paints.size())) return false;  // (GT4's colours: their own UI colours)
    std::vector<std::int64_t> &cache = g->body.paint_rgb;  // (H95: the loader's, else made here once)
    if (cache.empty()) {
        cache = paint_medians(g->body, car_type);
    }
    if (cache[static_cast<std::size_t>(paint)] < 0) return false;
    *rgb = static_cast<std::uint32_t>(cache[static_cast<std::size_t>(paint)]);
    return true;
}

// "_A".."_D", or a damageable instance's "_A1".."_D9" (CarE.c's "%s_%c%d")
bool is_body_part(const std::string &part) {
    // (the instance number has two digits from the 11th car of one model on - 2026-12-22, a LAN race of 12 NSXs: "F50_A10" was no body part, so
    // the donor F50's own dented body was drawn for that car: a spiky wreck)
    if (part.size() < 2 || part.size() > 4 || part[0] != '_' || part[1] < 'A' || part[1] > 'D') return false;
    for (std::size_t i = 2; i < part.size(); ++i)
        if (part[i] < '0' || part[i] > '9') return false;
    return true;
}

// (item 9, the lead 2026-11-16: the purple Zonda drawn with the Carrera GT's NFS body when a Carrera GT races too) in a race,
// the draws of the player's GT car's model-car body (<base>_A..D) tallied by what substitute did, logged every 300 frames
struct BodyTally { int gt = 0, other_car = 0, not_loaded = 0, no_fit = 0, glass_pass = 0, no_gt = 0; std::uint32_t last_model = 0, player_ri = 0; };
BodyTally g_tally;
void tally_report() {
    static std::uint64_t next = 0;
    const std::uint64_t now = ps2::frame_count();
    if (now < next) return;
    next = now + 300;
    const BodyTally &t = g_tally;
    if (t.gt + t.other_car + t.not_loaded + t.no_fit + t.glass_pass + t.no_gt)
        std::fprintf(stderr, "[gt3] frame %llu, the player's GT car's body draws: %d GT, %d not its own (car67_draw), %d not loaded, %d no fit, %d glass pass, %d no GT car matched (last model 0x%08X, its CarRenderInfo 0x%08X)\n",
                     static_cast<unsigned long long>(now), t.gt, t.other_car, t.not_loaded, t.no_fit, t.glass_pass, t.no_gt, t.last_model, t.player_ri);
    g_tally = {};
}

// the body's textures in a paint (-1 / 0: its own). GT4's colours (paint_blobs) are unpacked by the loader thread the first
// time a car wears one - the paint THAT car wore last until then (a frame or a few; the lead's R1 2026-11-19 08:18: its own
// textures there flashed the first colour between two others, "not smooth color to color like the vanilla game").
// (H160, the lead 2026-12-16: "the skins flicker and change from one to another if more than 1 GT90 is present in frame") until then
// 3 paints were kept a car TYPE and the one worn last was the type's, not the car's: four cars of a type in four paints dropped
// each other's every frame and wore each other's meanwhile. Kept now: every paint worn in the last 10 seconds, and the 3 last
// who: the car drawn (0: none known)
bool paint_ready(int paint, bool fetch) {  // unpacked (taken from the loader when it is done); fetch: asked for when it is not
    Body &b = g->body;
    if (paint <= 0 || paint >= static_cast<int>(b.paint_blobs.size()) || b.lazy.contains(paint)) return true;
    std::vector<std::pair<std::uint32_t, std::shared_ptr<PreparedTexture>>> done;
    {
        std::lock_guard<std::mutex> hold(g_loader.m);
        if (auto it = g_loader.paint_done.find({g->type, paint}); it != g_loader.paint_done.end()) {
            done = std::move(it->second);
            g_loader.paint_done.erase(it);
        } else {
            bool queued = !fetch || g_loader.unpacking == std::pair<std::int32_t, int>{g->type, paint};
            for (const Loader::PaintJob &j : g_loader.paint_jobs) queued = queued || (j.type == g->type && j.paint == paint);
            if (!queued) {
                if (!g_loader.started) g_loader.started = true, std::thread(loader_thread).detach();
                g_loader.paint_jobs.push_back({g->type, paint, b.paint_blobs[static_cast<std::size_t>(paint)]});
                g_loader.cv.notify_one();
            }
            return false;
        }
    }
    std::vector<TextureRef> list(b.textures.begin(), b.textures.end());
    for (auto &[index, t] : done) {
        if (index >= list.size()) continue;
        t->alpha_test = list[index]->alpha_test, t->clamp_s = list[index]->clamp_s, t->clamp_t = list[index]->clamp_t;
        native::upload_ahead(nullptr, t);
        list[index] = std::move(t);
    }
    b.lazy[paint] = std::move(list);
    b.lazy_used[paint] = native::render_tick();
    return true;
}

const std::vector<TextureRef> &paint_textures(int paint, std::uint32_t who) {
    Body &b = g->body;
    if (b.paint_blobs.empty())
        return paint >= 0 && paint < static_cast<int>(b.paints.size()) ? b.paints[static_cast<std::size_t>(paint)] : b.textures;
    const int count = static_cast<int>(b.paint_blobs.size());
    if (paint < 0 || paint >= count) paint = 0;
    const std::uint64_t now = native::render_tick();
    int wear = paint;
    bool ready = paint_ready(paint, true);
    // (the lead, 2026-12-22: the car select opened on a GT4 car in a saved paint "shows the default paint for a split second") a car in
    // the menus that has worn nothing yet waits for its paint (the loader's 13 ms; at most 100) and is never seen in the first colour
    if (!ready && !ps2::ld32(game::InGameFlag) && !b.shown.contains(who))
        for (int k = 0; k < 100 && !ready; ++k) std::this_thread::sleep_for(std::chrono::milliseconds(1)), ready = paint_ready(paint, true);
    if (!ready) {
        const auto last = b.shown.find(who);
        wear = last != b.shown.end() && (last->second == 0 || b.lazy.contains(last->second)) ? last->second : 0;
    } else if (!ps2::ld32(game::InGameFlag)) {  // the car select: the paints beside this one ahead of the pad
        for (int d : {1, -1, 2}) paint_ready((paint + d + count) % count, true);
    }
    if (static int told = 0; wear != paint && told < 40)
        ++told, std::fprintf(stderr, "[gt3] tick %llu: car %d (%08X) still in paint %d, %d unpacking (%zu kept)\n", static_cast<unsigned long long>(now), g->type, who, wear, paint, b.lazy.size());
    if (b.shown.size() > 64) b.shown.clear();
    b.shown[who] = wear;
    if (wear > 0) b.lazy_used[wear] = now;
    while (b.lazy.size() > 3) {  // the one unworn the longest, when that is over 10 seconds
        auto old = b.lazy.end();
        for (auto it = b.lazy.begin(); it != b.lazy.end(); ++it)
            if (it->first != wear && (old == b.lazy.end() || b.lazy_used[it->first] < b.lazy_used[old->first])) old = it;
        if (old == b.lazy.end() || now < b.lazy_used[old->first] + 600u) break;
        b.lazy_used.erase(old->first), b.lazy.erase(old);
    }
    return wear > 0 ? b.lazy[wear] : b.textures;
}

std::int32_t car_type_of(std::uint32_t model) { return drawn_type(model); }

// NFS_CAR_TIMING=1 (measuring, 2026-12-22): the game thread's time in the cars' drawing (CarRenderInfo::Render, the game's code included) and in
// substitute_part alone, per game loop, every 300 loops
namespace car_timing {
const bool on = [] { const char *e = std::getenv("NFS_CAR_TIMING"); return e && *e == '1'; }();
double render_ms = 0, substitute_ms = 0;
unsigned long renders = 0, substitutes = 0, loops = 0;
std::uint64_t last_frame = 0;
void loop_mark() {
    if (!on) return;
    const std::uint64_t f = ps2::frame_count();
    if (f == last_frame) return;
    last_frame = f;
    if (++loops < 300) return;
    std::fprintf(stderr, "[cartime] %lu loops: cars drawn %.2f ms a loop (%lu renders), substitute_part %.2f ms (%lu parts)\n", loops, render_ms / loops,
                 renders / loops, substitute_ms / loops, substitutes / loops);
    render_ms = substitute_ms = 0, renders = substitutes = loops = 0;
}
}  // namespace car_timing

static bool substitute_part(ModelJob &job, std::uint32_t solid, const Mat &matrix, std::uint32_t model);
// NFS_GT_SLOW_LOG=<ms>: a line for every part whose substitution took that long on the game thread (one-off work when a
// car or one of its parts comes into view: a mesh fitted, a plate placed)
bool substitute(ModelJob &job, std::uint32_t solid, const Mat &matrix, std::uint32_t model) {
    if (car_timing::on) {
        const auto t0 = std::chrono::steady_clock::now();
        const bool done = substitute_part(job, solid, matrix, model);
        car_timing::substitute_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), ++car_timing::substitutes;
        return done;
    }
    static const double limit = [] { const char *e = std::getenv("NFS_GT_SLOW_LOG"); return e ? std::atof(e) : 0.0; }();
    if (limit <= 0) return substitute_part(job, solid, matrix, model);
    const auto t0 = std::chrono::steady_clock::now();
    const bool done = substitute_part(job, solid, matrix, model);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (ms >= limit)
        std::fprintf(stderr, "[gt3] slow: frame %llu, %.2f ms for %s (solid 0x%08X, model 0x%08X)\n", static_cast<unsigned long long>(ps2::frame_count()), ms,
                     solid ? solid_name(solid).c_str() : "?", solid, model);
    return done;
}
static bool substitute_part(ModelJob &job, std::uint32_t solid, const Mat &matrix, std::uint32_t model) {
    if (!on() || !solid) return false;
    const std::string name = solid_name(solid);
    std::int32_t type = drawn_type(model);  // (-1 unknown: car67_draw still tries the player car's position)
    // (item 9) every distinct solid drawn within 3 of the player's car in a race (the first 40): what the player's car is made of
    if (ps2::ld32(game::InGameFlag)) {
        static std::vector<std::string> seen;
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
        if (car && seen.size() < 40) {
            const float dx = matrix[12] - ldf(car + 0x470u), dy = matrix[13] - ldf(car + 0x474u), dz = matrix[14] - ldf(car + 0x478u);
            if (dx * dx + dy * dy + dz * dz < 9.0f && std::find(seen.begin(), seen.end(), name) == seen.end()) {
                seen.push_back(name);
                const std::uint32_t ri = ps2::ld32(car + 0x4B0u);
                std::fprintf(stderr, "[gt3] item9 at the player's car: %s, model 0x%08X (%s its CarRenderInfo), drawn type %d\n", name.c_str(), model,
                             ri && model >= ri && model < ri + 0x930u ? "in" : "not in", type);
            }
        }
    }
    // (item 9, the lead: the purple Zonda raced with the Carrera GT's NFS body when a Carrera GT races too) the player's car's
    // own model car parts drawn from a model outside its CarRenderInfo (the game's copy shared with the other car of that
    // model, it seems): the player's when drawn where the player's car is
    bool shared_model = false;
    if (type < 0 && ps2::ld32(game::InGameFlag)) {
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
        const std::uint32_t info = car ? ps2::ld32(car + 0xCu) : 0;
        const std::int32_t pt = info ? static_cast<std::int32_t>(ps2::ld32(info + 0x534u)) : -1;
        const Car *pc = car_of(pt);
        // (at_player_car compares with g's type, not set yet here: the first try never matched) the draw within 3 of the car
        const float dx = matrix[12] - ldf(car + 0x470u), dy = matrix[13] - ldf(car + 0x474u), dz = matrix[14] - ldf(car + 0x478u);
        if (pc && name.rfind(pc->base, 0) == 0 && dx * dx + dy * dy + dz * dz < 9.0f) {
            type = pt, shared_model = true;
            static int told = 0;
            if (told++ < 6)
                std::fprintf(stderr, "[gt3] the player's car %d's %s drawn from model 0x%08X, outside its CarRenderInfo 0x%08X: taken as the player's (at its place)\n",
                             pt, name.c_str(), model, car ? ps2::ld32(car + 0x4B0u) : 0u);
        }
    }
    Car *gt = nullptr;  // the Gran Turismo car whose NFS model car this solid is
    for (Car &c : g_cars)
        if (name.rfind(c.base, 0) == 0 && (type < 0 || type == c.type)) gt = &c;
    if (!gt && !(ps2::ld32(game::InGameFlag) && name.size() > 2 && name.compare(name.size() - 2, 2, "_A") == 0)) {
        // (H83 step B) any other car the player drives / the car select shows: its own NFS tyre with the GT4 rim chosen for
        // it in the Customize screen, the tyre where and as big as the game draws it (only its rim parts left out)
        const bool tyre = name.find("_TIRE_") != std::string::npos, blur = name.find("_WHEEL_BLUR") != std::string::npos,
                   brake = name.find("_BRAKE_") != std::string::npos;
        if (type < 0 || car_of(type) || !(tyre || blur || brake)) return false;
        // (2026-11-18: AI racers' draws have their types now) the Customize screen's rims are the player's car's
        if (const RaceCar *rc = ps2::ld32(game::InGameFlag) ? race_car_of(model) : nullptr; rc && rc->car != player_car()) return false;
        float rim_scale = 1.0f;
        const Body *rim = car_rim(type, &rim_scale);
        if (!rim) return false;
        if (brake) return scaled_brake(job, solid, rim_scale);
        if (blur) {
            // the spinning-wheel picture over the tyre shows the car's own rim (faintly: the lead's R1 2026-11-10 19:53,
            // the 911 paused in a replay): not drawn, as on car 67
            for (ModelJob::Strip &s : job.strips) s.texture = nullptr;
            job.own_strips_hidden = true;
            return true;
        }
        return rim_in_tyre(job, solid, rim, 1.0f, false, rim_scale);
    }
    // (H90, the lead 2026-11-15: "if an opponent is the donor car of my add-on car, the donor car body is loaded instead")
    // what the race draws of a GT car's model-car body: the player's car type, its CarRenderInfo, and draws of that body
    // that are not the player's (the opponent's own, expected) or are the player's but not taken
    if (ps2::ld32(game::InGameFlag) && name.size() > 2 && name.compare(name.size() - 2, 2, "_A") == 0) {
        static int told = 0;
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
        const std::uint32_t info = car ? ps2::ld32(car + 0xCu) : 0, ri = car ? ps2::ld32(car + 0x4B0u) : 0;
        const std::int32_t player_type = info ? static_cast<std::int32_t>(ps2::ld32(info + 0x534u)) : -1;
        if (told < 12 && car_of(player_type) && name.rfind(car_of(player_type)->base, 0) == 0) {
            ++told;
            std::fprintf(stderr, "[gt3] race draw %s: model 0x%08X, drawn type %d; the player's car 0x%08X type %d (RideInfo type %d), CarRenderInfo 0x%08X%s\n",
                         name.c_str(), model, type, car, player_type, ri ? static_cast<std::int32_t>(ps2::ld32(ps2::ld32(ri + 0x4u))) : -1, ri,
                         gt ? " -> the GT body" : " -> NFS's body");
        }
    }
    // (item 9) every race draw of a body part of the player's car's model car (<base>_A..D), the first 30: where it comes
    // from and what is decided (the body never reached the tally in the lead's purple Zonda race)
    if (ps2::ld32(game::InGameFlag)) {
        static int told = 0;
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
        const std::uint32_t info = car ? ps2::ld32(car + 0xCu) : 0, ri = car ? ps2::ld32(car + 0x4B0u) : 0;
        const std::int32_t pt = info ? static_cast<std::int32_t>(ps2::ld32(info + 0x534u)) : -1;
        const Car *pc = car_of(pt);
        if (told < 30 && pc && name.rfind(pc->base, 0) == 0 && is_body_part(name.substr(std::strlen(pc->base)))) {
            ++told;
            const float dx = matrix[12] - ldf(car + 0x470u), dy = matrix[13] - ldf(car + 0x474u), dz = matrix[14] - ldf(car + 0x478u);
            std::fprintf(stderr, "[gt3] item9 frame %llu %s: model 0x%08X (ri 0x%08X..+0x930, Car 0x%08X), %.2f from the player's car, type %d%s, GT car %d\n",
                         static_cast<unsigned long long>(ps2::frame_count()), name.c_str(), model, ri, car, std::sqrt(dx * dx + dy * dy + dz * dz),
                         type, shared_model ? " (shared)" : "", gt ? gt->type : -1);
        }
    }
    // (item 9) the player's GT car's body draws, by outcome
    std::int32_t player_gt = -1;
    std::uint32_t player_ri = 0;
    if (ps2::ld32(game::InGameFlag)) {
        tally_report();
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
        const std::uint32_t info = car ? ps2::ld32(car + 0xCu) : 0;
        player_ri = car ? ps2::ld32(car + 0x4B0u) : 0;
        const std::int32_t pt = info ? static_cast<std::int32_t>(ps2::ld32(info + 0x534u)) : -1;
        const Car *pc = car_of(pt);
        const bool body_name = pc && name.rfind(pc->base, 0) == 0 && is_body_part(name.substr(std::strlen(pc->base)));
        if (body_name && ((player_ri && model >= player_ri && model < player_ri + 0x930u) || shared_model)) player_gt = pt;
    }
    const auto tally = [&](int BodyTally::*field) {
        if (player_gt < 0) return;
        ++(g_tally.*field);
        g_tally.last_model = model, g_tally.player_ri = player_ri;
    };
    static std::set<std::string> plates_told;
    if (static const bool log = std::getenv("NFS_GT_PLATE_LOG") != nullptr; log && name.find("_LICENSE_PLAT") != std::string::npos)
        if (plates_told.insert(name).second)
            for (const ModelJob::Strip &st : job.strips) {
                std::fprintf(stderr, "[gt3] plate %s: flags %08X material %d:", name.c_str(), st.flags, st.material);
                if (st.material >= 0 && static_cast<std::size_t>(st.material) < job.materials.size())
                    for (const std::uint32_t w : job.materials[static_cast<std::size_t>(st.material)]) std::fprintf(stderr, " %08X", w);
                std::fprintf(stderr, "\n");
            }
    if (!gt) {
        tally(&BodyTally::no_gt);
        return false;
    }
    g = gt;
    const std::string part = name.substr(std::strlen(gt->base));
    // (item 9) the body LODs <base>_A.._D, and the damageable copies CarRenderInfo uses for a second instance of a model
    // (CarE.c: "%s_%c%d" when the ride CanBeVertexDamaged and its InstanceIndex is not 0: CARRERAGT_A1 for the purple
    // Zonda raced with a Carrera GT loaded first; taken for another part, the NFS body was drawn, in the shards)
    const bool body = is_body_part(part);
    // (step 4: "_LICENSE_PLAT" - HP2 cuts solid names at 23 letters: MURCIELAGO_LICENSE_PLAT, its plates were never hidden)
    const bool hide = (part.rfind("_SCUFFS", 0) == 0 && part.find_first_not_of("0123456789", 7) == std::string::npos) || part.rfind("_SIDE_MIRROR", 0) == 0 || part.rfind("_LICENSE_PLAT", 0) == 0 || part.rfind("_WIPER", 0) == 0;
    int paint = -1;
    g_draw_ri = 0;
    if (!car67_draw(matrix, model, &paint, shared_model)) {
        if (body) tally(&BodyTally::other_car);
        return false;
    }
    if (!ensure_loaded()) {
        if (body) tally(&BodyTally::not_loaded);
        return false;
    }
    if (!body && !hide) return wheel_part(job, part, matrix, solid);
    if (hide && part.rfind("_LICENSE_PLAT", 0) == 0 && plate_part(job, part, matrix, solid)) return true;  // (step 4: HP2's plates)
    if (hide) {
        for (ModelJob::Strip &s : job.strips) s.texture = nullptr;
        job.own_strips_hidden = true;
        return true;
    }
    // the 911 body's solid at LOD A fits the GT3 body (its pointer: this solid's name with _A)
    if (part == "_A") g->body_a = solid;
    if (!g->body_a) g->body_a = solid;  // (a lower LOD first: fitted to it)
    const MeshRef mesh = fitted(g->body_a);
    if (!mesh) {
        tally(&BodyTally::no_fit);
        return false;
    }
    // (H79) the paint (new_cars.cpp: car 67's skin -> GT3 paint), when the file has paints
    const std::vector<TextureRef> &textures = paint_textures(paint, ps2::ld32(game::InGameFlag) && g_draw_ri ? g_draw_ri : model);
    // (2026-11-18: two AI cars of one type in different paints logged every frame: ~55000 lines a run) the player's car only
    if (paint != g->told_paint && g_draw_ri && g_draw_ri == (player_car() ? ps2::ld32(player_car() + 0x4B0u) : 0u))
        g->told_paint = paint, std::fprintf(stderr, "[gt3] car %d's body in paint %d (of %zu)\n", g->type, paint, std::max(g->body.paints.size(), g->body.paint_blobs.size()));
    static const bool trace = std::getenv("NFS_GT3_TRACE") != nullptr;  // debugging: each body draw (which pass, height)
    if (trace) {
        int blends = 0;
        for (const ModelJob::Group &gr : job.groups) blends += gr.blend ? 1 : 0;
        std::fprintf(stderr, "[gt3trace] frame %llu %s groups %zu (blended %d) sorted %zu strips %zu z %.3f lower %.3f\n",
                     static_cast<unsigned long long>(ps2::frame_count()), name.c_str(), job.groups.size(), blends, job.sorted.size(), job.strips.size(),
                     static_cast<double>(matrix[14]), static_cast<double>(g->body_lower));
    }
    g_lamps = lamp_state(model);
    g_broken = 0;
    if (std::any_of(g->body.prims.begin(), g->body.prims.end(), [](const Prim &p) { return (p.gt_branch & (16 | 32)) != 0; })) {
        g_broken = broken_lamps(model);
        // (one side broken: the other side's say whether they are lit)
        if (g_lamps >= 0) g_lamps = (g_broken & 0x30 ? 1 : 0) | (g_broken & 0xC0 ? 2 : 0);
        g_broken &= 15;
    }
    read_damage();
    // (the lead 2026-11-18: "enable all brake lights and headlights (dim mode) in the car select") the front end's GT cars with
    // their lamps on: headlights (GT4's lit units, pods up; NFS's flares as the front end has them) and brake lights
    // (the lead 2026-12-17: brake lights on the pedal only) the dim tail lamps there, not the braking ones
    if (!ps2::ld32(game::InGameFlag)) g_lamps = 1;  // (every car's: car_select_lamps, frame())
    if (g_lamps >= 0) g_lamps &= ~((g_dark_head ? 1 : 0) | (g_dark_tail ? 2 : 0));
    g_popup = popup_car(g->type) ? popup_pos(g_draw_ri ? g_draw_ri : model, g_lamps >= 0 && (g_lamps & 1)) : -1.0f;  // (the lead: the Cizeta as long as the others)
    // (M-100: GT4 bodies, whose lamps the importer marks; 2026-11-19: and the GT3 cars wearing GT4's body, by its lamp table)
    if ((g->nose > 0 || !lamp_table(*g).empty()) && mesh) place_flares(model, *mesh, g->body.prims);
    if (static int told = 0; told < 4 && g_lamps >= 0 && g_lamps != g->told_lamps) {
        ++told;
        g->told_lamps = g_lamps;
        std::fprintf(stderr, "[gt3] car %d's lamps (NFS's state): head %s, brake %s\n", g->type, (g_lamps & 1) ? "on" : "off", (g_lamps & 2) ? "on" : "off");
    }
    if (!put_in(job, g->body.prims, textures, mesh, g->shifted, false)) {
        // (0g) a pass with no grouped strip: the front end's glass pass (CarRenderInfo::Render flags 8: only the alpha-sorted
        // strips, the 911's windows and lamp glass). The GT3 glass is drawn with its body in the main pass: the 911's not drawn
        // (the lead, 2026-11-10: "the glass and headlight glass stayed at the same height")
        for (ModelJob::Strip &s : job.strips) s.texture = nullptr;
        job.own_strips_hidden = true;
        tally(&BodyTally::glass_pass);
        return true;
    }
    tally(&BodyTally::gt);
    g->car_matrix = matrix, g->car_frame = native::render_tick();  // (step 0c) the wheels are placed in this frame
    {  // (2026-11-18) per CarRenderInfo
        auto it = std::find_if(g->placed.begin(), g->placed.end(), [](const Car::Placed &pl) { return pl.ri == g_draw_ri; });
        if (it == g->placed.end()) {
            if (g->placed.size() > 32) g->placed.erase(g->placed.begin());
            g->placed.push_back({g_draw_ri, matrix, native::render_tick()});
        } else {
            it->matrix = matrix, it->frame = native::render_tick();
        }
    }
    for (int k = 0; k < 3; ++k) job.matrix[static_cast<std::size_t>(12 + k)] -= g->body_lower * matrix[static_cast<std::size_t>(8 + k)];  // (0f)
    if (g->body_pitch != 0.0f) {
        // (H90) the rake: forward / up rows turned about the car's left axis at pitch_x along it (+ nose down)
        const float c = native::exact::cos(g->body_pitch), sn = native::exact::sin(g->body_pitch);
        Mat m = job.matrix;
        for (int k = 0; k < 3; ++k) {
            const float f = job.matrix[static_cast<std::size_t>(k)], u = job.matrix[static_cast<std::size_t>(8 + k)];
            m[static_cast<std::size_t>(k)] = c * f - sn * u, m[static_cast<std::size_t>(8 + k)] = sn * f + c * u;
        }
        // keep the point pitch_x along the car where it was
        for (int k = 0; k < 3; ++k) m[static_cast<std::size_t>(12 + k)] += g->pitch_x * (job.matrix[static_cast<std::size_t>(k)] - m[static_cast<std::size_t>(k)]);
        job.matrix = m;
    }
    return true;
}

// (the lead 2026-11-22: "check the beta version of the game, it had tail lights on even during the evening races which the
// release version skipped") CarRenderInfo::Render gives each light flare an intensity and draws it (eRenderLightFlare) when
// it is above 0. The beta: at evening / night (CurrentTrackInfo +0x44 TimeOfDay 2 / 3) the head glows 0.75 and the three
// brake flares (hashes 0x7EFCF06F, 0x5F09C5E2, 0x34970013; CarLightsBrokenStates +0x374 bits 4, 8, 0x10) a passive glow
// (its constant DAT_00324B84), + 16 x the pedal while braking. The release (0x00120EF8) gives the passive glow only to cars
// whose +0x14 object's +8 is 3 and sets only the head glow at evening / night (2, 3, 4): no tail glow, in races and in the
// car select (drawn as an evening race: render_front_end_car). Modern: Render is called through; the flares it drew are
// noted (eRenderLightFlare observed) and each unbroken brake flare it skipped is drawn at the release's own passive constant
// (the one its +0x14 == 3 branch loads, gp - 32348) with the matrix Render made for its flares - its first frame-buffer
// allocation (m = CurrentBufferPos at entry + 0x120, after its eLightContext). NFS_TAIL_GLOW=0: off
bool g_flare_note = false;
std::vector<std::uint32_t> g_flares_drawn;
std::unordered_map<std::uint32_t, std::uint64_t> g_reversing;  // (type 2 flares the game drew: the frame; game thread)

bool g_draw_own = false;  // (car_render) a fog / semi light being drawn

bool render_light_flare(ps2::Cpu &c) {
    if (c.r[5].w[0] && own_kind(c.r[5].w[0]) && !g_draw_own) return true;  // (ours: car_render's)
    if (g_dark_head || g_dark_tail) {  // (off at this time of day by the lead's file)
        const int type = c.r[5].w[0] ? ps2::ld8(c.r[5].w[0] + 0xDu) : -1;
        // (the lead's R1 2026-12-22, the 911 police car: "New cop cars dont have their matching flashing headlights") never the police
        // flashers (7 / 8: A532FC46 / A7E6EA53): Render lights them only while the car's CopLights are on, by CopLightsHeadlights - the
        // daytime switch of the lead's file had turned them off with the headlights on our police cars (EA's have no row there)
        if ((g_dark_head && type == 0) || (g_dark_tail && type == 1)) return true;
    }
    if (!g_tail_only.empty() && std::find(g_tail_only.begin(), g_tail_only.end(), c.r[5].w[0]) != g_tail_only.end())
        c.f[12] = std::bit_cast<std::uint32_t>(std::min(std::bit_cast<float>(c.f[12]), 0.75f));
    if (g_flare_note && g_flares_drawn.size() < 64) g_flares_drawn.push_back(c.r[5].w[0]);
    return false;  // (the game's own runs)
}

// (the lead 2026-12-14: "remove the native car's LOD, that way we just have one car model per car to trace and not bounce
// back and forth ... get the old behaviour with the new LODs") ONE BODY AND ONE SET OF TYRES PER CAR, THE RACE UNCHANGED.
// The game's ForceCarLOD / ForceTireLOD = LOD_A does it but the race goes another way: CarRenderInfo::Render makes the
// car's shadow with the CAR'S OWN TopologyCoordinate (Car +0x520, the one its driving looks the road up with) - the hull
// shadow (GetElevation + convex_hull) when the body's LOD is under 3, four more GetElevation when it is 0 - and every
// GetElevation moves the polygon it found to the front of that coordinate's list (release 0x152234), so a forced LOD
// changes the lists' order and with it what the driving finds (the list of race frame 130, the world's seed at 586).
// So Render keeps choosing its LOD (every look-up as the game's) and only the MODELS it then takes are LOD A's: for the
// call Body[1..3] (+0x40 + 24 x lod) and Tires[1..2][0..1] (+0xA0) carry Body[0]'s / Tires[0]'s NameHash, Solid,
// replacement table and counts (+8 .. +0x17; the list links +0 / +4 stay), put back after it. A slot without a solid
// stays empty (Render's choice walks while the next body has one). ONLY IN A PICTURE DRAWN FROM THE LIST (list::drawing):
// without it (NFS_NATIVE_LIST=0, the older recordings) the drawing code's emulated time is the game's, more triangles
// carry a game loop past a vsync and the race goes another way (the night stress drive: race frame 730 of 3,012; with
// the list all 3,024 frames the same, the day drive all 1,318). NFS_CAR_LOD=0: the game's models.
struct ModelKeep { std::uint32_t at, w[4]; };
int lod_a_models(std::uint32_t ri, ModelKeep *keep) {
    int n = 0;
    const auto put = [&](std::uint32_t dst, std::uint32_t src) {
        const std::uint32_t d = ps2::ld32(dst + 12u), a = ps2::ld32(src + 12u);
        if (!d || !a || d == a) return;
        ModelKeep &k = keep[n++];
        k.at = dst;
        for (std::uint32_t j = 0; j < 4; ++j) k.w[j] = ps2::ld32(dst + 8u + 4u * j), ps2::st32(dst + 8u + 4u * j, ps2::ld32(src + 8u + 4u * j));
    };
    for (std::uint32_t lod = 1; lod < 4; ++lod) put(ri + 0x40u + 24u * lod, ri + 0x40u);
    for (std::uint32_t t = 1; t < 3; ++t)
        for (std::uint32_t w = 0; w < 2; ++w) put(ri + 0xA0u + 24u * (2u * t + w), ri + 0xA0u + 24u * w);
    return n;
}

// (2026-12-16, the lead: "the default light color for taillights that are on during night is white?") a reverse lamp's flare is always Enabled; whether the
// car reverses shows only in that the game draws it
bool reverse_lamp_on(std::uint32_t flare) {
    const auto it = g_reversing.find(flare);
    return it != g_reversing.end() && ps2::frame_count() - it->second <= 4;
}

// LAN play (LAN_PLAY_PLAN.md): the car with this CarRenderInfo is a player's whose machine is gone or who is paused: drawn see-through (50 %)
bool lan_gone_car(std::uint32_t ri) {
    if (const int count = native::lan_stream::players()) {  // (a streamed network race: lan_stream.cpp)
        for (const RaceCar &rc : race_cars())
            if (rc.ri == ri)
                for (int k = 0; k < count; ++k)
                    if (!native::lan_stream::is_local(k) && (native::lan_stream::paused(k) || native::lan_stream::lost(k)) && native::lan_stream::car_of(k) == rc.car) return true;
        return false;
    }
    const int n = ps2::lan_players();
    if (n < 2) return false;
    for (const RaceCar &rc : race_cars()) {
        if (rc.ri != ri) continue;
        for (int k = 0; k < n; ++k)
            if (const std::uint32_t player = ps2::lan_lost(k) || ps2::lan_paused(k) ? ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(k)) : 0u; player && ps2::ld32(player + 4u) == rc.car)
                return true;
    }
    return false;
}

static bool car_render_impl(ps2::Cpu &c);
bool car_render(ps2::Cpu &c) {
    if (!car_timing::on) return car_render_impl(c);
    car_timing::loop_mark();
    static int depth = 0;
    const auto t0 = std::chrono::steady_clock::now();
    ++depth;
    const bool done = car_render_impl(c);
    --depth;
    if (depth == 0) car_timing::render_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), ++car_timing::renders;
    return done;
}
static bool car_render_impl(ps2::Cpu &c) {
    if (native::port::coupling_skip("cars")) return true;  // H124 experiment (port/coupling_probe.hpp)
    static bool reentry = false;
    static const bool on_env = [] { const char *e = std::getenv("NFS_TAIL_GLOW"); return !(e && *e == '0'); }();
    static const bool lod_a = [] { const char *e = std::getenv("NFS_CAR_LOD"); return !e || *e == 'a' || *e == '1'; }();
    if (reentry || !native::modern_mode::on()) return false;
    if (native::ghost::camera_inside(c.r[4].w[0], c.r[5].w[0])) return true;
    const std::uint32_t info = ps2::ld32(game::CurrentTrackInfo);
    const std::int16_t time = info ? static_cast<std::int16_t>(ps2::ld16(info + 0x44u)) : -1;
    bool glow = on_env && (time == 2 || time == 3 || time == 4);
    // (the car viewer's Lights tab) this car's own switches: Render told another time of day for the call (2: its lights on by themselves, 0: only when used)
    std::int32_t told_time = time;
    bool dark_head = false, dark_tail = false;
    const bool racing = ps2::ld32(game::InGameFlag) != 0;
    std::int32_t own_type = -1;
    if (racing) {
        for (const RaceCar &rc : race_cars())
            if (rc.ri == c.r[4].w[0]) own_type = rc.type;
    } else {
        std::uint32_t node = ps2::ld32(game::FrontEndRenderingCarList);
        for (int k = 0; node && node != game::FrontEndRenderingCarList && k < 16; node = ps2::ld32(node), ++k)
            if (ps2::ld32(node + 8u) == c.r[4].w[0]) own_type = static_cast<std::int32_t>(ps2::ld32(node + 0xCu));
    }
    const std::uint32_t forced = ps2::ld32(game::ForceHeadlightsOn);
    g_own_tail = false, g_tail_only.clear();
    const Car::Lights *const own = own_type >= 0 && time >= 0 && time < 5 ? own_lights(own_type) : nullptr;
    const bool game_car = own_type >= 0 && !car_of(own_type);
    float fog_glow = 0, semi_glow = 0;
    if (own) {
        const int now = racing ? time : 5;
        // (the lead 2026-12-17: "dim tail lights are on basically when the headlights are on ... for glints it is headlight + semi + tail, fogs are always on, brake
        // lights come on on brake press") one switch, the headlights' hours; the file's other rows are not asked any more
        const bool head = own->on[0][now], tail = head;
        // (the horn flashes the headlights - Car::HeadlightsState - from 0.75 to 1: the semi lights their share of it, the fog lights never)
        // (RenderSingleFlare multiplies the colour and the alpha, and the size, by the strength: the light goes with its square - 0.4 x 0.75 showed 16 %, not seen at all)
        fog_glow = kHeadGlow * std::sqrt(kFogLevel);
        semi_glow = own->semi * (headlights_switched(c.r[4].w[0]) ? 1.0f : head ? kHeadGlow : 0.0f);
        if (!head && (!tail || game_car)) told_time = 0;  // (a game car's lamp glass is lit by the hour told: its tail glow is drawn below)
        else if (time < 2) told_time = 2;
        glow = on_env && tail, g_own_tail = tail;
        dark_head = !head && !headlights_switched(c.r[4].w[0]), dark_tail = !tail && !pedal_down(c.r[4].w[0]);
        if (!racing && !head) ps2::st32(game::ForceHeadlightsOn, 0);
    }
    g_tail_lit = own ? own->on[0][racing ? time : 5] : lights_by_default();
    g_own_fog = fog_glow > 0, g_own_semi = semi_glow > 0, g_own_semi_level = own ? own->semi : 0.0f;
    const std::uint32_t ri = c.r[4].w[0], view = c.r[5].w[0], m = ps2::ld32(game::CurrentBufferPos) + 0x120u;
    if (ri && game_car) game_car_flares(ri, own);
    ModelKeep keep[7];
    const int kept = lod_a && ri && native::list::drawing() ? lod_a_models(ri, keep) : 0;
    const std::uint32_t see_through = !racing || !ri ? 0u : lan_gone_car(ri) ? 0x40000000u : native::ghost::draw_mark(ri);  // (ghost.cpp: a Free Run's ghost)
    if (!glow && !kept && told_time == time && !dark_head && !dark_tail && !g_own_fog && !g_own_semi && !see_through) {
        ps2::st32(game::ForceHeadlightsOn, forced);
        return false;
    }
    const float passive = std::bit_cast<float>(ps2::ld32(c.r[28].w[0] - 32348u));
    const ps2::Reg128 ra = c.r[31];
    g_flares_drawn.clear();
    {
        ps2::NoUnwind hold;
        reentry = true, g_flare_note = glow;
        g_dark_head = dark_head, g_dark_tail = dark_tail;
        if (told_time != time) ps2::st16(info + 0x44u, static_cast<std::uint16_t>(told_time));
        if (see_through) native::set_draw_mark(see_through);
        // a ghost has no shadow: Render draws the soft one and the contact one only with their textures (ShadowTexture +0x35C, ShadowRampTexture +0x360)
        const bool no_shadow = see_through && native::ghost::draw_mark(ri);
        const std::uint32_t shadow[2] = {ps2::ld32(ri + 0x35Cu), ps2::ld32(ri + 0x360u)};
        if (no_shadow) ps2::st32(ri + 0x35Cu, 0), ps2::st32(ri + 0x360u, 0);
        ps2::call(c, game::CarRenderInfo_Render, 32);
        if (no_shadow) ps2::st32(ri + 0x35Cu, shadow[0]), ps2::st32(ri + 0x360u, shadow[1]);
        if (see_through) native::set_draw_mark(0);
        if (told_time != time) ps2::st16(info + 0x44u, static_cast<std::uint16_t>(time));
        if (ps2::ld32(game::ForceHeadlightsOn) != forced) ps2::st32(game::ForceHeadlightsOn, forced);
        g_dark_head = g_dark_tail = false;
        reentry = false, g_flare_note = false;
    }
    if (g_reversing.size() > 256) g_reversing.clear();
    for (const std::uint32_t node : g_flares_drawn)
        if (node && ps2::ld8(node + 0xDu) == 2) g_reversing[node] = ps2::frame_count();
    for (int i = 0; i < kept; ++i)
        for (std::uint32_t j = 0; j < 4; ++j) ps2::st32(keep[i].at + 8u + 4u * j, keep[i].w[j]);
    // (m was Render's: the frame buffer moved past it; else the allocation failed and Render drew no flare matrix)
    if ((fog_glow > 0 || semi_glow > 0) && ri && m && ps2::ld32(game::CurrentBufferPos) >= m + 0x40u) {
        const std::uint32_t broken = ps2::ld32(ri + 0x374u), list = ri + 0x368u;
        std::uint32_t node = ps2::ld32(list);
        for (int guard = 0; node && node != list && guard < 64; ++guard, node = ps2::ld32(node)) {
            const char kind = own_kind(node);
            const float light = kind == 'F' ? fog_glow : kind == 'S' ? semi_glow : 0.0f;
            if (light <= 0.0f || (broken & (ps2::ld32(node + 8u) == 0xACEC665Cu ? 1u : 2u))) continue;  // (broken with its side's headlight)
            ps2::NoUnwind hold;
            c.r[4].sd[0] = static_cast<std::int32_t>(view), c.r[5].sd[0] = static_cast<std::int32_t>(node), c.r[6].sd[0] = static_cast<std::int32_t>(m);
            c.f[12] = std::bit_cast<std::uint32_t>(light);
            g_draw_own = true;
            ps2::call(c, game::eRenderLightFlare, 32);
            g_draw_own = false;
        }
    }
    if (glow && ri && m && ps2::ld32(game::CurrentBufferPos) >= m + 0x40u && passive > 0.0f && passive <= 1.0f) {
        const std::uint32_t broken = ps2::ld32(ri + 0x374u), list = ri + 0x368u;
        std::uint32_t node = ps2::ld32(list);
        for (int guard = 0; node && node != list && guard < 64; ++guard, node = ps2::ld32(node)) {
            const std::uint32_t hash = ps2::ld32(node + 8u);
            const std::uint32_t bit = hash == 0x7EFCF06Fu ? 4u : hash == 0x5F09C5E2u ? 8u : hash == 0x34970013u ? 0x10u : 0u;
            if (!bit || (broken & bit) || std::find(g_flares_drawn.begin(), g_flares_drawn.end(), node) != g_flares_drawn.end()) continue;
            ps2::NoUnwind hold;
            c.r[4].sd[0] = static_cast<std::int32_t>(view), c.r[5].sd[0] = static_cast<std::int32_t>(node), c.r[6].sd[0] = static_cast<std::int32_t>(m);
            c.f[12] = std::bit_cast<std::uint32_t>(passive);
            ps2::call(c, game::eRenderLightFlare, 32);
        }
    }
    c.r[31] = ra;
    return true;
}

}  // namespace native::gt3_body
NFS_NATIVE(game::RenderFrontEndCar_hook, "RenderFrontEndCar", native::gt3_body::render_front_end_car);
NFS_NATIVE(game::CarRenderInfo_Render_hook, "CarRenderInfo::Render", native::gt3_body::car_render);
NFS_NATIVE(game::eRenderLightFlare_hook, "eRenderLightFlare", native::gt3_body::render_light_flare);
