// LAN play, the lobby's cars: lan_lobby_cars.hpp. How the game does it (OPEN_WORK.md "The LAN lobby remake", release addresses there):
// tCarModelViewer makes a FrontEndRenderingCar for a RideInfo on view 1, asks TheCarLoader for the car, and once it is loaded ReInits it and makes
// it visible; each tick it gives it its place, its body's matrix and its wheels' (the CarTypeInfo's wheel positions); tEventTreeView holds the
// StillCameraMover of view 1. Here the same for up to sixteen cars at once (a LAN game's most), each at its own place of a 3 x 2 grid in front of one
// camera far back (a quarter of the reward car's size). ALL the lobby's cars are made and stay loaded; a page (six of them, the next every two
// seconds) only chooses which are Visible and placed - a page change loads nothing (2026-12-23: before, a change dropped the old page's cars and
// loaded the new one's from the disc, 1 - 2 seconds a car: over six players none would have been seen). A car goes when its player leaves or
// takes another car, and when the lobby closes.
//
// NFS_LAN_LOBBY_VIEW="back,dx,dz,cx,cz,yaw,fov" (tests): the camera's distance (x the reward camera's, 4), the cars' spacing across and down (m),
// the grid's shift right / up (m), the cars' turn (degrees), the camera's field of view (the game's units, 6000). NFS_LAN_LOBBY_CARS=0: none.

#include "lan_lobby_cars.hpp"
#include "hud_label.hpp"

#include "game/game.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <array>
#include <utility>
#include <vector>
#include <bit>
#include <chrono>
#include <cmath>
#include <string>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace native::lan_lobby_cars {

namespace {

constexpr int kSlots = 16;
constexpr std::uint32_t kView = 1;
struct Slot {
    int type = -1, skin = -1;
    std::uint32_t car = 0, ride = 0;  // the game's FrontEndRenderingCar (0x290) and its RideInfo (ours: 16 bytes of the front end's memory)
    bool loaded = false;  // the car loader has it (ReInit done); Visible (+0x274) besides only on the page shown
    int who = -1;         // the player (the list's index) it stands for this tick, -1: nobody's
};
std::array<Slot, kSlots> g_slots;
std::uint32_t g_camera = 0;
std::uint64_t g_frame = 0, g_shown_at = 0;
int g_refused = 0;  // cars the game's memory had no room for (bMalloc: 0), told once each
std::chrono::steady_clock::time_point g_asked_at{}, g_told_at{};  // the first car asked of the loader; the last progress line
std::uint64_t g_told_frame = 0;
bool g_all_told = false;
float g_turn = 0;
bool g_switched_on = false;  // view 1 was made active here (off again at close)

struct View {
    float sync = std::getenv("NFS_LAN_LOBBY_SYNC") ? static_cast<float>(std::atof(std::getenv("NFS_LAN_LOBBY_SYNC"))) : 1.0f;  // (NFS_LAN_LOBBY_SYNC=0: every car the same turn in the world)
    float name_x = 2.3f, name_z = 2.0f, name_h = 11.0f;  // the name: metres left of and above the car's middle, its letters' height (NFS_LAN_LOBBY_NAME="x,z,h")
    int across = 3;  // (the lead, 2026-12-23: "3x2" - the eighth number; two rows of it a page. 4 x 2 was 3.45,5.37,4.2,-3.1,0.35,0,6000,4)
    float back = 7.96f, dx = 5.37f, dz = 3.15f, cx = -2.33f, cz = 0.26f, yaw = 0.0f;  // (the panel: 4 x 2, 140 x 110 of 960 x 540 a place)
    int fov = 2000;  // (the lead's Desk drawing, 2026-12-23: "Is the angle different?" - at the reward camera's 33 degrees (6000) the side columns still looked turned
                     // otherwise, a wide lens' shear; a narrow lens 3.07 times as far (7.96 = 2.59 x 3.07) shows the same size and every car alike)
};
const View &view() {
    static const View v = [] {
        View r;
        if (const char *e = std::getenv("NFS_LAN_LOBBY_NAME")) std::sscanf(e, "%f,%f,%f", &r.name_x, &r.name_z, &r.name_h);
        if (const char *e = std::getenv("NFS_LAN_LOBBY_VIEW"))
            std::sscanf(e, "%f,%f,%f,%f,%f,%f,%d,%d", &r.back, &r.dx, &r.dz, &r.cx, &r.cz, &r.yaw, &r.fov, &r.across), r.across = std::clamp(r.across, 1, 4);
        return r;
    }();
    return v;
}
bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_LAN_LOBBY_CARS"); return !(e && *e == '0'); }();
    return v;
}

std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        int r = 4;
        for (std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        ps2::call(c, fn, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}
void stf(std::uint32_t at, float v) { ps2::st32(at, std::bit_cast<std::uint32_t>(v)); }
float ldf(std::uint32_t at) { return std::bit_cast<float>(ps2::ld32(at)); }
struct V3 {
    float x, y, z;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 unit(V3 a) {
    const float n = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
    return n > 1e-6f ? a * (1.0f / n) : V3{1, 0, 0};
}
V3 ldv(std::uint32_t at) { return {ldf(at), ldf(at + 4), ldf(at + 8)}; }
void stv(std::uint32_t at, V3 v, float w) { stf(at, v.x), stf(at + 4, v.y), stf(at + 8, v.z), stf(at + 12, w); }
// a bMatrix4 (rows; row 3 the place): the identity turned about z, at `place`
void matrix(std::uint32_t at, float turn, V3 place) {
    const float co = std::cos(turn), si = std::sin(turn);
    const float m[16] = {co, si, 0, 0, -si, co, 0, 0, 0, 0, 1, 0, place.x, place.y, place.z, 1};
    for (std::uint32_t k = 0; k < 16; ++k) stf(at + 4u * k, m[k]);
}

std::uint32_t g_shadow = 0;
bool g_shadow_kept = false;

// A car's end. ~FrontEndRenderingCar (release 0011E7D8) first calls eWaitUntilRenderingDone (00111DD8), which spins while RenderQueueExecuting
// (0032F650) or WaitingForBufferSwap (0032F654) is set - flags an interrupt clears, and no interrupt is taken inside call() (NoUnwind): the
// game stood still for good the moment the lobby was left with Triangle (2026-12-23, the 16 car test; so with 6 cars and before this day's
// work). So a car that goes is first only made unseen and kept in g_going; sweep() (at once, then every frame) ends it the game's way when
// both flags are clear (the wait then returns at once), and after 3 frames unseen (nothing drawn of it any more) by hand: the destructor's
// own three calls - ~CarRenderInfo (+8), ~eModel (+0x270), the node taken out of FrontEndRenderingCarList and ~bTNode(this, 3), which frees
// it - their addresses read from the destructor's jal / j (+0x28, +0x40, +0x70), the flags' from the wait's `lw x, off(gp)`.
bool g_tags_up = false;  // the players' names are set as tags (hud_label): taken away when the cars go
int g_trace = 0;  // (a search, 2026-12-23: the frames after a car is asked for, each step named - where the game stands still)
#define LOBBY_TR(what) do { if (g_trace > 0) std::fprintf(stderr, "[lan lobby trace] f%llu %s\n", static_cast<unsigned long long>(g_frame), what); } while (0)
struct Going {
    Slot s;
    std::uint64_t since;
};
std::vector<Going> g_going;
bool rendering_done(ps2::Cpu &c) {
    static std::vector<std::uint32_t> flags;  // (gp offsets)
    static bool read = false;
    if (!read) {
        read = true;
        const std::uint32_t jal = ps2::ld32(game::FrontEndRenderingCar_dtor + 0x14u);
        if ((jal >> 26) == 3u)
            for (std::uint32_t wait = (jal & 0x03FFFFFFu) << 2, k = 0; k < 0x148u; k += 4) {
                const std::uint32_t op = ps2::ld32(wait + k);
                if ((op >> 26) == 0x23u && ((op >> 21) & 31u) == 28u && std::find(flags.begin(), flags.end(), op & 0xFFFFu) == flags.end()) flags.push_back(op & 0xFFFFu);
            }
        std::fprintf(stderr, "[lan lobby] the game's wait for rendering reads %d flags\n", static_cast<int>(flags.size()));
    }
    if (flags.empty()) return false;
    for (std::uint32_t off : flags)
        if (ps2::ld32(c.r[28].w[0] + static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(off))))) return false;
    return true;
}
void sweep(ps2::Cpu &c) {
    // (2026-12-23, the two-game test: a car unloaded while the loader was at another's files left the loader broken - the game stood still at
    // once, or the next time that car was asked for. So a car ends only while the loader is idle, and no new car is asked for while one still
    // has to end: show())
    if (ps2::ld32(game::TheCarLoader + 0xCu)) return;
    int games = 0, hand = 0, lost = 0;
    for (std::size_t i = 0; i < g_going.size();) {
        Slot &s = g_going[i].s;
        const std::uint32_t d = game::FrontEndRenderingCar_dtor;
        if (s.car && rendering_done(c)) {
            std::fprintf(stderr, "[lan lobby] car %d ends the game's way (frame %llu, %llu after it went)\n", s.type, static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(g_frame - g_going[i].since));
            call(c, d, {s.car, 3u}), ++games;
        } else if (s.car && g_frame < g_going[i].since + 600) {  // (3 until 2026-12-23: the game stood still in the lobby of one player, the first car swapped - by hand only as the last way)
            ++i;
            continue;
        } else if (s.car) {
            const std::uint32_t j1 = ps2::ld32(d + 0x28u), j2 = ps2::ld32(d + 0x40u), j3 = ps2::ld32(d + 0x70u);
            std::fprintf(stderr, "[lan lobby] car %d ends by hand (frame %llu)\n", s.type, static_cast<unsigned long long>(g_frame));
            if ((j1 >> 26) == 3u && (j2 >> 26) == 3u && (j3 >> 26) == 2u) {
                if (const std::uint32_t info = ps2::ld32(s.car + 8u)) call(c, (j1 & 0x03FFFFFFu) << 2, {info, 3u}), ps2::st32(s.car + 8u, 0);
                if (const std::uint32_t model = ps2::ld32(s.car + 0x270u)) call(c, (j2 & 0x03FFFFFFu) << 2, {model, 3u}), ps2::st32(s.car + 0x270u, 0);
                const std::uint32_t next = ps2::ld32(s.car), prev = ps2::ld32(s.car + 4u);
                ps2::st32(prev, next), ps2::st32(next + 4u, prev);
                call(c, (j3 & 0x03FFFFFFu) << 2, {s.car, 3u}), ++hand;
            } else {
                ++lost;  // (a destructor of another shape: the car left as it is, unseen)
            }
        }
        if (s.ride) {
            std::fprintf(stderr, "[lan lobby] car %d: its unload\n", s.type);
            call(c, game::CarLoader_Unload, {game::TheCarLoader, s.ride});
            call(c, game::bFree, {s.ride});
            std::fprintf(stderr, "[lan lobby] car %d: unloaded\n", s.type);
        }
        g_going.erase(g_going.begin() + static_cast<std::ptrdiff_t>(i));
    }
    if (games || hand || lost)
        std::fprintf(stderr, "[lan lobby] %d cars ended: %d the game's way (its rendering done), %d by hand (3 frames unseen), %d left (unknown destructor); %u bytes free\n", games + hand + lost,
                     games, hand, lost, call(c, game::bCountFreeMemory, {0u}));
}
void drop(ps2::Cpu &c, Slot &s) {
    if (s.car) ps2::st32(s.car + 0x274u, 0);
    if (s.car || s.ride) g_going.push_back({s, g_frame});
    s = Slot{};
    sweep(c);
}
void make(ps2::Cpu &c, Slot &s, int type, int skin) {
    if (static const bool trace = std::getenv("NFS_LAN_LOBBY_TRACE") != nullptr; trace) g_trace = 90;
    LOBBY_TR("make");
    s.ride = call(c, game::bMalloc, {0x10u, 0u, 0u, 0x10u});
    s.car = s.ride ? call(c, game::bMalloc, {0x290u, 0u, 0u, 0x10u}) : 0u;
    if (!s.car) {
        if (s.ride) call(c, game::bFree, {s.ride});
        s = Slot{};
        if (g_refused++ < 32) std::fprintf(stderr, "[lan lobby] car %d (skin %d): NO MEMORY (bMalloc gave 0; %u bytes free)\n", type, skin, call(c, game::bCountFreeMemory, {0u}));
        return;
    }
    for (std::uint32_t k = 0; k < 0x10u; k += 4) ps2::st32(s.ride + k, 0);
    ps2::st32(s.ride, static_cast<std::uint32_t>(type));  // RideInfo: Type +0, InstanceIndex +4, SkinNumber +5
    ps2::st8(s.ride + 5u, static_cast<std::uint8_t>(skin));
    LOBBY_TR("ctor");
    call(c, game::FrontEndRenderingCar_ctor, {s.car, s.ride, kView});
    LOBBY_TR("ctor done");
    ps2::st32(s.car + 0x274u, 0);  // Visible: when it is loaded
    ps2::st32(game::TheCarLoader + 4u, 1), ps2::st32(game::TheCarLoader + 8u, 1);  // RoundRobinFlag, InFrontEndFlag (tCarModelViewer::BeginLoadingCar)
    ps2::st8(s.ride + 4u, static_cast<std::uint8_t>(call(c, game::CarLoader_Load, {game::TheCarLoader, s.ride})));
    LOBBY_TR("load asked");
    call(c, game::CarLoader_BeginLoading, {game::TheCarLoader, 0u});
    LOBBY_TR("loading begun");
    s.type = type, s.skin = skin, s.loaded = false;
    std::fprintf(stderr, "[lan lobby] car %d (skin %d): asked of the car loader\n", type, skin);
}

}  // namespace

void close(ps2::Cpu &c) {
    if (g_tags_up) native::hud_label::set_tags({}), g_tags_up = false;  // (the names stayed over the race's Starting Grid, 2026-12-23)
    bool any = g_camera != 0;
    for (Slot &s : g_slots) any = any || s.car, drop(c, s);
    if (g_camera) call(c, game::StillCameraMover_dtor, {g_camera, 3u});
    g_camera = 0;
    if (g_switched_on) ps2::st8(game::eViews + 0x80u * kView + 4u, 0), g_switched_on = false;
    if (g_shadow_kept) ps2::st32(game::CarShadowElevationFE, g_shadow), g_shadow_kept = false;
    g_refused = 0, g_asked_at = {}, g_all_told = false;
    if (any) std::fprintf(stderr, "[lan lobby] the cars taken away (%d still to end)\n", static_cast<int>(g_going.size()));
}

void aim_reflection(ps2::Cpu &c, std::uint32_t position) {
    static const bool on_ = [] { const char *e = std::getenv("NFS_LAN_LOBBY_AIM"); return !(e && *e == '0'); }();
    if (!on_ || !g_camera || position < 0x20u) return;
    bool ours = false;
    for (const Slot &s : g_slots) ours = ours || (s.car && s.car + 0x20u == position);
    if (!ours) return;
    // as eEnvMap::UpdateCameras (release 001175C8): eCreateLookAtMatrix(m, the viewer, the car, envmap_fakeup), its fourth column and
    // row cleared, 1 in the corner - into hack_man_matrix, which CarRenderInfo::Render hands the light context. The game writes it
    // anew every frame (UpdateEnvironmentMapCameras), so nothing is put back
    static std::uint32_t scratch = 0;
    if (!scratch) scratch = call(c, game::bMalloc, {0x40u, 0u, 0u, 0x10u});
    if (!scratch) return;
    call(c, game::eCreateLookAtMatrix, {scratch, g_camera + 0x30u, position, game::envmap_fakeup});
    for (std::uint32_t k : {12u, 28u, 44u, 48u, 52u, 56u}) ps2::st32(scratch + k, 0);
    stf(scratch + 60u, 1.0f);
    for (std::uint32_t k = 0; k < 0x40u; k += 4) ps2::st32(game::hack_man_matrix + k, ps2::ld32(scratch + k));
}

void frame(ps2::Cpu &c) {
    ++g_frame;
    LOBBY_TR("frame");
    if (g_trace > 0) --g_trace;
    bool any = g_camera != 0;
    for (const Slot &s : g_slots) any = any || s.car;
    if (any && g_frame > g_shown_at + 30) close(c);
    if (!g_going.empty()) sweep(c);
    // (2026-12-25, the lead's F9: a lobby of one player never showed its car - in show()'s tick the game's rendering flags are never clear, so
    // a loaded car waited there until another player's car came. Here, where the cars that go end, they are: the loaded car ReInit and shown)
    if (!g_camera) return;
    for (Slot &s : g_slots)
        if (s.car && !s.loaded && rendering_done(c) && call(c, game::CarLoader_IsLoaded, {game::TheCarLoader, s.ride, 0u})) {
            call(c, game::FrontEndRenderingCar_ReInit, {s.car, s.ride});
            s.loaded = true;
            std::fprintf(stderr, "[lan lobby] car %d: loaded (%.1f s)\n", s.type, std::chrono::duration<double>(std::chrono::steady_clock::now() - g_asked_at).count());
        }
}

void show(ps2::Cpu &c, const std::vector<Car> &real) {
    if (!on()) return;
    LOBBY_TR("show");
    if (!g_going.empty()) sweep(c);  // (the screen's tick: where the game itself ends its cars)
    LOBBY_TR("swept");
    // NFS_LAN_LOBBY_TEST_CARS="type:skin,type:skin,..." (tests: these cars in place of the players', to see all the places)
    static const std::vector<Car> test = [] {
        std::vector<Car> v;
        if (const char *e = std::getenv("NFS_LAN_LOBBY_TEST_CARS"))
            for (const char *p = e; *p;) {
                int type = 0, skin = 0, n = 0;
                if (std::sscanf(p, "%d:%d%n", &type, &skin, &n) < 2) break;
                v.push_back({type, skin, "Test " + std::to_string(v.size() + 1), (v.size() & 1) != 0});
                p += n;
                if (*p == ',') ++p;
            }
        return v;
    }();
    const std::vector<Car> &cars = test.empty() || real.empty() ? real : test;
    g_shown_at = g_frame;
    // over a page (two rows): pages, the next every two seconds
    const View &v = view();
    const std::size_t per = static_cast<std::size_t>(v.across) * 2;
    const std::size_t pages = (cars.size() + per - 1) / per;
    const std::size_t page = pages > 1 ? static_cast<std::size_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 2) % pages : 0;
    // NFS_LAN_LOBBY_LENGTHS=1 (the lead: "good way to check for clipping is using the car with the longest body in all slots"): the car
    // types by wheelbase (CarTypeInfo Wheels +0x120, the longest first), once
    static const bool lengths = [] { const char *e = std::getenv("NFS_LAN_LOBBY_LENGTHS"); return e && *e == '1'; }();
    static bool lengths_told = false;
    if (lengths && !lengths_told) {
        lengths_told = true;
        std::vector<std::pair<float, int>> all;
        for (int t = 0; t < 150; ++t) {
            const std::uint32_t info = ps2::ld32(game::CarTypeInfoArray) + static_cast<std::uint32_t>(t) * 0x560u;
            if (!ps2::ld8(info) || ps2::ld8(info) > 0x7Eu) continue;
            float base = 0;
            for (std::uint32_t a = 0; a < 4; ++a)
                for (std::uint32_t b = 0; b < 4; ++b)
                    for (std::uint32_t k = 0; k < 3; ++k) base = std::max(base, std::fabs(ldf(info + 0x120u + 0x20u * a + 4u * k) - ldf(info + 0x120u + 0x20u * b + 4u * k)));
            if (base > 1.0f && base < 5.0f) all.push_back({base, t});
        }
        std::sort(all.rbegin(), all.rend());
        std::fprintf(stderr, "[lan lobby] the longest wheelbases:");
        for (std::size_t i = 0; i < all.size() && i < 10; ++i) std::fprintf(stderr, " car %d %.2f m", all[i].second, static_cast<double>(all[i].first));
        std::fprintf(stderr, "\n");
    }
    // (the lead: "turning same like that") as the reward car: 0.01 a tick (tCarModelRewardCarRotateZStep)
    if ((g_turn += 0.01f) > 6.2831853f) g_turn -= 6.2831853f;
    if (!g_camera) {
        g_camera = call(c, game::bMalloc, {0x70u, 0u, 0u, 0x10u});
        if (g_camera) call(c, game::StillCameraMover_ctor, {g_camera, kView});
    }
    // the reward car's camera, `back` times as far from what it looks at
    const V3 look0 = ldv(game::tCarModelViewerRewardLook), eye0 = ldv(game::tCarModelViewerRewardEye);
    const V3 forward = unit(look0 - eye0), right = unit(cross(forward, {0, 0, 1})), up = cross(right, forward);
    const V3 look = look0 + right * v.cx + up * v.cz, eye = look + (eye0 - look0) * v.back;
    if (g_camera) {
        stv(g_camera + 0x30u, eye, 0), stv(g_camera + 0x40u, look, 0);
        ps2::st16(g_camera + 0x60u, static_cast<std::uint16_t>(v.fov));
    }
    // view 1 (eViews[1], 0x80 each: Active +4, pRenderTarget0 +0x30 with its own Active +8): eDisplayFrame draws the front end's cars of an
    // active view only; the event screen and the car select switch it on, this screen does not
    const std::uint32_t view1 = game::eViews + 0x80u * kView, target = ps2::ld32(view1 + 0x30u);
    static bool told = false;
    if (!told) std::fprintf(stderr, "[lan lobby] view 1: active %d, render target %08X (active %d)\n", ps2::ld8(view1 + 4u), target, target ? static_cast<int>(ps2::ld32(target + 8u)) : -1);
    if (!told && target)
        std::fprintf(stderr, "[lan lobby] its target: relative %d centre %d scissor %d %d %d x %d, frame %d x %d at %08X mode %d, z test %d, view H %.3f near %.2f far %.1f fov %.1f\n",
                     static_cast<int>(ps2::ld32(target + 0x0Cu)), static_cast<int>(ps2::ld32(target + 0x10u)), static_cast<int>(ps2::ld32(target + 0x14u)), static_cast<int>(ps2::ld32(target + 0x18u)),
                     static_cast<int>(ps2::ld32(target + 0x1Cu)), static_cast<int>(ps2::ld32(target + 0x20u)), static_cast<int>(ps2::ld32(target + 0x30u)), static_cast<int>(ps2::ld32(target + 0x34u)),
                     ps2::ld32(target + 0x28u), static_cast<int>(ps2::ld32(target + 0x24u)), static_cast<int>(ps2::ld32(target + 0x44u)), ldf(view1 + 0x08u), ldf(view1 + 0x0Cu), ldf(view1 + 0x10u), ldf(view1 + 0x18u));
    if (!ps2::ld8(view1 + 4u)) ps2::st8(view1 + 4u, 1), g_switched_on = true;
    // the front end's car shadows lie at ONE height (CarShadowElevationFE, CarRenderInfo::Render): right under the reward car, wrong under
    // two rows of cars one above the other - far below the picture while the lobby's cars are up
    if (!g_shadow_kept) g_shadow = ps2::ld32(game::CarShadowElevationFE), g_shadow_kept = true, stf(game::CarShadowElevationFE, -5000.0f);
    if (!told) told = true, std::fprintf(stderr, "[lan lobby] the reward camera: eye (%.2f %.2f %.2f) look (%.2f %.2f %.2f); ours: eye (%.2f %.2f %.2f) look (%.2f %.2f %.2f), camera %08X\n",
                                         eye0.x, eye0.y, eye0.z, look0.x, look0.y, look0.z, eye.x, eye.y, eye.z, look.x, look.y, look.z, g_camera);
    // (a car asked for while the loader was busy with another: its files are begun when the loader is free - CarLoader LoadingInProgress +0xC)
    bool waiting = false;
    for (const Slot &s : g_slots) waiting = waiting || (s.car && !s.loaded);
    LOBBY_TR(waiting ? (ps2::ld32(game::TheCarLoader + 0xCu) ? "waiting, the loader busy" : "waiting, begin loading") : "none waiting");
    if (waiting && !ps2::ld32(game::TheCarLoader + 0xCu)) call(c, game::CarLoader_BeginLoading, {game::TheCarLoader, 0u});
    LOBBY_TR("begun");
    if (waiting && g_frame % 300 == 150) {  // (a car that never comes: what the loader holds - LoadedCar NumInstances +8, Loading +9, Loaded +0xA, name +0x10)
        std::fprintf(stderr, "[lan lobby] waiting; the loader: in progress %d;", static_cast<int>(ps2::ld32(game::TheCarLoader + 0xCu)));
        int n = 0;
        for (std::uint32_t head = game::TheCarLoader + 0x10u, o = ps2::ld32(head); o && o != head && n < 40; o = ps2::ld32(o), ++n) {
            char name[33] = {};
            for (int k = 0; k < 32; ++k) name[k] = static_cast<char>(ps2::ld8(o + 0x10u + static_cast<std::uint32_t>(k)));
            std::fprintf(stderr, " %s(%d %d %d)", name, ps2::ld8(o + 8u), ps2::ld8(o + 9u), ps2::ld8(o + 0xAu));
        }
        std::fprintf(stderr, "; skins:");
        n = 0;
        for (std::uint32_t head = game::TheCarLoader + 0x18u, o = ps2::ld32(head); o && o != head && n < 40; o = ps2::ld32(o), ++n)
            std::fprintf(stderr, " %d/%d(%d %d %d)", static_cast<int>(ps2::ld32(o + 8u)), ps2::ld8(o + 0xDu), ps2::ld8(o + 0x10u), ps2::ld8(o + 0x11u), ps2::ld8(o + 0x12u));
        std::fprintf(stderr, "\n");
        for (const Slot &s : g_slots)  // (which of the two keeps it unshown: the game's rendering flags, or the loader's answer)
            if (s.car && !s.loaded) {
                const bool done = rendering_done(c);
                std::fprintf(stderr, "[lan lobby] car %d: rendering done %d, the loader says loaded %d\n", s.type, done ? 1 : 0,
                             static_cast<int>(call(c, game::CarLoader_IsLoaded, {game::TheCarLoader, s.ride, 0u})));
                break;
            }
    }
    // whose car each slot holds: a player keeps the slot it had while its car is the same; a player moved up the list (one before it left)
    // takes a slot with its car from further on; a slot nobody claims is dropped, a player without one gets a free slot and a load
    std::array<int, kSlots> slot_of;
    slot_of.fill(-1);
    const int players = static_cast<int>(std::min(cars.size(), static_cast<std::size_t>(kSlots)));
    std::array<bool, kSlots> claimed{};
    for (int pass = 0; pass < 2; ++pass)
        for (int k = 0; k < players; ++k) {
            if (slot_of[static_cast<std::size_t>(k)] >= 0) continue;
            for (int i = 0; i < kSlots; ++i) {
                const Slot &s = g_slots[static_cast<std::size_t>(i)];
                if (claimed[static_cast<std::size_t>(i)] || !s.car || s.type != cars[static_cast<std::size_t>(k)].type || s.skin != cars[static_cast<std::size_t>(k)].skin) continue;
                if (pass == 0 && s.who != k) continue;
                claimed[static_cast<std::size_t>(i)] = true, slot_of[static_cast<std::size_t>(k)] = i;
                break;
            }
        }
    for (int i = 0; i < kSlots; ++i)
        if (!claimed[static_cast<std::size_t>(i)] && g_slots[static_cast<std::size_t>(i)].car) drop(c, g_slots[static_cast<std::size_t>(i)]);
    for (int k = 0; k < players; ++k) {
        if (slot_of[static_cast<std::size_t>(k)] >= 0) continue;
        if (!g_going.empty()) break;  // (first the cars that go: sweep)
        for (int i = 0; i < kSlots; ++i) {
            Slot &s = g_slots[static_cast<std::size_t>(i)];
            if (claimed[static_cast<std::size_t>(i)] || s.car) continue;
            if (g_asked_at == std::chrono::steady_clock::time_point{}) {
                g_asked_at = g_told_at = std::chrono::steady_clock::now(), g_told_frame = g_frame;
                std::fprintf(stderr, "[lan lobby] %d cars to load; %u bytes of the game's memory free\n", players, call(c, game::bCountFreeMemory, {0u}));
            }
            make(c, s, cars[static_cast<std::size_t>(k)].type, cars[static_cast<std::size_t>(k)].skin);
            if (s.car) claimed[static_cast<std::size_t>(i)] = true, slot_of[static_cast<std::size_t>(k)] = i, g_all_told = false;
            break;
        }
    }
    for (Slot &s : g_slots) s.who = -1;
    int loaded = 0;
    std::vector<native::hud_label::Tag> tags;
    for (int k = 0; k < players; ++k) {
        if (slot_of[static_cast<std::size_t>(k)] < 0) continue;
        Slot &s = g_slots[static_cast<std::size_t>(slot_of[static_cast<std::size_t>(k)])];
        s.who = k;
        const Car *want = &cars[static_cast<std::size_t>(k)];
        LOBBY_TR("is loaded?");
        // (ReInit ends the car's old render info: it waits as the destructor does, for flags no call() of ours ever sees cleared - the host
        // stood still in it when a joiner's car came, 2026-12-23. So only in a tick where the game's rendering is done)
        if (!s.loaded && rendering_done(c) && call(c, game::CarLoader_IsLoaded, {game::TheCarLoader, s.ride, 0u})) {
            LOBBY_TR("reinit");
            call(c, game::FrontEndRenderingCar_ReInit, {s.car, s.ride});
            LOBBY_TR("reinit done");
            s.loaded = true;
            std::fprintf(stderr, "[lan lobby] car %d: loaded, shown in place %d (%.1f s)\n", s.type, k + 1,
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - g_asked_at).count());
        }
        loaded += s.loaded;
        // the page shown: its cars Visible (FrontEndRenderingCar +0x274: the game draws no other) and placed; the others stay loaded, unseen
        const int i = k - static_cast<int>(page * per);
        const bool seen_now = s.loaded && i >= 0 && i < static_cast<int>(per);
        ps2::st32(s.car + 0x274u, seen_now ? 1u : 0u);
        if (i < 0 || i >= static_cast<int>(per)) continue;
        // its place: across the camera's picture, the grid's middle at what the camera looks at (on the ground as the reward car: z as its own)
        const int col = i % v.across, row = i / v.across;
        const V3 place = look0 + right * ((static_cast<float>(col) - 0.5f * static_cast<float>(v.across - 1)) * v.dx) + up * ((0.5f - static_cast<float>(row)) * v.dz);
        stv(s.car + 0x20u, place, 0);
        // (the lead: "top left names for each car in a fitting font size ... For ready state we make their player name from white to
        // orange") its name at the car's top left, through view 1's world-to-screen matrix (eView +0x4C; as hud4.cpp's race tags)
        if (want && !want->name.empty()) {
            const std::uint32_t ws = ps2::ld32(view1 + 0x4Cu);
            const V3 at = place - right * v.name_x + up * v.name_z;
            float q[4];
            for (std::uint32_t n = 0; ws && n < 4; ++n) q[n] = at.x * ldf(ws + 4u * n) + at.y * ldf(ws + 16u + 4u * n) + at.z * ldf(ws + 32u + 4u * n) + ldf(ws + 48u + 4u * n);
            if (ws && q[3] > 1e-5f && target)
                tags.push_back({q[0] / q[3] - (2048.0f - static_cast<float>(ps2::ld32(target + 0x30u)) * 0.5f), q[1] / q[3] - (2048.0f - static_cast<float>(ps2::ld32(target + 0x34u)) * 0.5f),
                                v.name_h, want->name, want->ready ? 0x0020A0FFu : 0u, false});
        }
        // (the lead: "it seems they are not in sync") the camera sees a car at the side from another angle than one in the middle, so the
        // same turn looked different from column to column: each turned on by the angle its sight line makes with the camera's (about z)
        const V3 sight = place - eye, axis = look - eye;
        const float seen = v.sync * (std::atan2(sight.y, sight.x) - std::atan2(axis.y, axis.x));
        matrix(s.car + 0x30u, v.yaw * 3.14159265f / 180.0f + g_turn + seen, {0, 0, 0});
        const std::uint32_t info = ps2::ld32(game::CarTypeInfoArray) + static_cast<std::uint32_t>(s.type) * 0x560u;
        for (std::uint32_t w = 0; w < 4; ++w) {
            const V3 wheel = ldv(info + 0x120u + 0x20u * w);
            // (the lead: "the front wheels are not turned like the reward car") tCarModelViewer::Tick: the front two turned about z by
            // CarSelectTireSteerAngle (a bAngle, 0x1090 = 23.3 degrees), tyres and brakes alike
            const float steer = w < 2 ? static_cast<float>(ps2::ld16(game::CarSelectTireSteerAngle)) * (6.2831853f / 65536.0f) : 0.0f;
            matrix(s.car + 0x70u + 0x40u * w, steer, wheel), matrix(s.car + 0x170u + 0x40u * w, steer, wheel);
        }
    }
    if (!tags.empty()) native::hud_label::set_tags(tags), g_tags_up = true;
    // (the 16 car test, 2026-12-23) how far the loading is, every 5 seconds while cars are awaited and once when all are there: the cars
    // loaded, the game's free memory (bCountFreeMemory, pool 0), this process' memory, the lobby's ticks a second. NFS_LAN_LOBBY_LOG=1: on and on
    static const bool log_on = [] { const char *e = std::getenv("NFS_LAN_LOBBY_LOG"); return e && *e == '1'; }();
    const auto now = std::chrono::steady_clock::now();
    const double since = std::chrono::duration<double>(now - g_told_at).count();
    const bool all = players > 0 && loaded == players;
    if (players > 0 && ((all && !g_all_told) || ((log_on || !all) && since >= 5.0))) {
        long rss = 0;
        if (std::FILE *f = std::fopen("/proc/self/status", "r")) {
            char line[128];
            while (std::fgets(line, sizeof line, f))
                if (std::sscanf(line, "VmRSS: %ld", &rss) == 1) break;
            std::fclose(f);
        }
        std::fprintf(stderr, "[lan lobby] %d of %d cars loaded%s after %.1f s (%d refused); page %d of %d; %u bytes free; the process %ld MB; %.1f ticks a second\n", loaded, players,
                     all && !g_all_told ? " - ALL" : "", std::chrono::duration<double>(now - g_asked_at).count(), g_refused, static_cast<int>(page) + 1, static_cast<int>(pages),
                     call(c, game::bCountFreeMemory, {0u}), rss / 1024, since > 0 ? static_cast<double>(g_frame - g_told_frame) / since : 0.0);
        g_told_at = now, g_told_frame = g_frame, g_all_told = all;
    }
}

}  // namespace native::lan_lobby_cars
