// The lighting studio's free camera (studio_cam.hpp; the lead, 2026-12-16: "why does the ingame studio not have freecam? dont edit photo
// mode that is different"). In the main menu's STUDIO race it is on by itself once the race runs: the world paused, muted, no HUD, flown
// as the track editor's and as far as one likes (free_cam.cpp). L3 goes to the car and back to the camera, behind the car where it
// stands. The race is the lead's own free run in Modern mode: nothing of it is in a check.
#include "studio_cam.hpp"
#include "paths.hpp"

#include "free_cam.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"
#include "gpu_renderer.hpp"
#include "hud_label.hpp"
#include "modern_mode.hpp"
#include "players.hpp"
#include "track_editor.hpp"

#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include "ps2/os.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace native::studio_cam {
namespace {

// (the controller's bits: ps2/native.hpp host_buttons)
constexpr std::uint16_t kSelect = 1u << 0, kR1 = 1u << 11, kL3 = 1u << 1, kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7, kCross = 1u << 14, kL2 = 1u << 8, kR2 = 1u << 9, kL1 = 1u << 10, kTriangle = 1u << 12, kCircle = 1u << 13;
constexpr std::uint16_t kSquare = 1u << 15;
constexpr float kFast = 5.0f, kSlow = 0.25f, kFovRate = 30.0f;  // (degrees / s)

bool g_session = false, g_started = false;  // started: this race has had its camera
bool g_flying = false, g_releasing = false;  // releasing: the pad kept from the game until every button is up
bool g_help = true;
std::uint16_t g_held = 0xFFFF;

float stick(std::uint64_t pad, int shift) {
    const float f = (static_cast<float>((pad >> shift) & 0xFF) - 128.0f) / 127.0f;
    return std::fabs(f) < 0.12f ? 0.0f : std::clamp(f, -1.0f, 1.0f);
}

// ---- the saved views (STUDIO_DESIGN.md 3): tuning/studio/views_<track>.txt, a line a view: eye, look, field of view, roll, the car's place and
// heading, the name. Saved with cross or from the page; the page also renames and deletes (the file is read again at every use)
struct View {
    float v[12] = {};  // eye 0-2, look 3-5, fov 6, roll 7, the car 8-10, its heading 11
    std::string name;
};
std::string g_note;
std::chrono::steady_clock::time_point g_note_until{};
int g_view = -1;
std::vector<track_editor::Texel> g_pool;  // (square under the crosshair: textures edited together; blue while the crosshair is up)
bool g_aim = false;  // the crosshair (circle): what it is on glows, cross hands that texture to the page
std::chrono::steady_clock::time_point g_glow_until{};

// (the lead, 2026-12-16: "I highlight a texture and press X, then the web ui will load in the texture's individual ... color") picked.txt:
// the track, the texture's hash and name; the page looks at it (bake_page.py)
void pick_texture(const track_editor::Texel &t);

int track() {
    const std::uint32_t info = guest::rd<std::uint32_t>(game::CurrentTrackInfo);
    return info ? guest::rd<std::uint8_t>(info + 0x41) : 0;
}
std::string folder() {
    static const std::string dir = [] { const char *e = std::getenv("NFS_STUDIO_TUNE"); return std::string(e && *e ? e : native::paths::data("tuning/studio")); }();
    return dir;
}
std::string views_path() { return folder() + "/views_" + std::to_string(track()) + ".txt"; }
std::vector<View> views() {
    std::vector<View> list;
    std::ifstream in(views_path());
    for (std::string line; std::getline(in, line);) {
        std::istringstream w(line);
        View v;
        bool ok = true;
        for (float &x : v.v) ok = ok && (w >> x) && std::isfinite(x);
        if (!ok) continue;
        std::getline(w >> std::ws, v.name);
        list.push_back(v);
    }
    return list;
}
void note(const std::string &text) {
    g_note = text;
    for (char &ch : g_note) ch = ch == '_' ? ' ' : static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));  // (the font has no _: the whole line was not drawn)
    g_note_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
}
void car_at(std::uint32_t player, float pos[3], float &heading) {
    const std::uint32_t state = guest::rd<std::uint32_t>(player + 4) + 0x40u;
    for (std::uint32_t k = 0; k < 3; ++k) pos[k] = guest::rd<float>(state + 0x20u + 4u * k);
    heading = std::atan2(guest::rd<float>(state + 0x54u), guest::rd<float>(state + 0x50u));
}
void save_view(std::uint32_t player, std::string name) {
    const std::size_t n = views().size();
    if (name.empty()) name = "Spot " + std::to_string(n + 1);
    View v;
    free_cam::get(v.v, v.v + 3);
    v.v[6] = free_cam::fov(), v.v[7] = free_cam::roll();
    car_at(player, v.v + 8, v.v[11]);
    std::ofstream out(views_path(), std::ios::app);
    char line[256];
    std::snprintf(line, sizeof line, "%.3f %.3f %.3f %.3f %.3f %.3f %.2f %.4f %.3f %.3f %.3f %.4f ", v.v[0], v.v[1], v.v[2], v.v[3], v.v[4], v.v[5], v.v[6], v.v[7], v.v[8], v.v[9], v.v[10], v.v[11]);
    out << line << name << '\n';
    out.flush();
    g_view = static_cast<int>(n);
    note(out ? "Saved: " + name : "Not saved");
    std::fprintf(stderr, "[studio] %s: %s\n", out ? "view saved" : "view NOT saved", name.c_str());
}
void go_to(ps2::Cpu &c, std::uint32_t player, const std::vector<View> &list, int i) {
    if (i < 0 || i >= static_cast<int>(list.size())) return;
    const View &v = list[static_cast<std::size_t>(i)];
    float pos[3], heading = 0;
    car_at(player, pos, heading);
    if (std::hypot(pos[0] - v.v[8], pos[1] - v.v[9]) > 0.5f || std::fabs(std::remainder(heading - v.v[11], 6.2831853f)) > 0.05f)  // (the car too: its reflections are the same then)
        track_editor::put_car(c, guest::rd<std::uint32_t>(player + 4), v.v + 8, v.v[11]);
    free_cam::set(v.v, v.v + 3);
    free_cam::set_fov(v.v[6]);
    free_cam::set_roll(v.v[7]);
    g_view = i;
    note(std::to_string(i + 1) + " of " + std::to_string(list.size()) + ": " + v.name);
    std::fprintf(stderr, "[studio] view %d: %s\n", i + 1, v.name.c_str());
}
// picked.txt: a line a texture, the one picked last first; none left: the track alone. The page takes them all (one: its own curves, more: the pool)
bool write_picked(const std::vector<track_editor::Texel> &list) {
    const std::string path = folder() + "/picked.txt";
    {
        std::ofstream out(path + ".new");
        char line[64];
        if (list.empty()) out << track() << '\n';
        for (const track_editor::Texel &t : list) {
            std::snprintf(line, sizeof line, "%d 0x%08x ", track(), t.hash);
            out << line << t.name << '\n';
        }
    }
    return ps2::os::replace_file(path + ".new", path);
}
// cross: this texture alone, the pool is let go
void pick_texture(const track_editor::Texel &t) {
    g_pool.clear();
    const bool ok = write_picked({t});
    note(ok ? "Picked: " + t.name : "Not picked");
    std::fprintf(stderr, "[studio] texture %08x %s %s\n", t.hash, t.name.c_str(), ok ? "picked" : "NOT picked");
}
// square: into the pool, or out of it again (the lead, 2026-12-16: "Square could do multiple pick ... will turn blue")
void pool_texture(const track_editor::Texel &t) {
    const auto at = std::find_if(g_pool.begin(), g_pool.end(), [&](const track_editor::Texel &q) { return q.hash == t.hash; });
    const bool out = at != g_pool.end();
    if (out) g_pool.erase(at);
    else if (g_pool.size() >= kLitPool) return note("The pool is full");
    else g_pool.insert(g_pool.begin(), t);
    const bool ok = write_picked(g_pool);
    note(ok ? (out ? "Out: " : "In: ") + t.name + "   Pool: " + std::to_string(g_pool.size()) : "Not picked");
    std::fprintf(stderr, "[studio] texture %08x %s %s the pool, %zu in it%s\n", t.hash, t.name.c_str(), out ? "out of" : "into", g_pool.size(), ok ? "" : ", NOT written");
}
// the page's wish (studio_page.py): request.txt, "go <track> <number from 0>" or "save <track> <name>"; taken away when done, which tells the page
std::string take_request() {
    static std::chrono::steady_clock::time_point next{};
    const auto now = std::chrono::steady_clock::now();
    if (now < next) return {};
    next = now + std::chrono::milliseconds(150);
    const std::string path = folder() + "/request.txt";
    std::ifstream in(path);
    std::string line;
    if (!in || !std::getline(in, line)) return {};
    in.close();
    std::istringstream w(line);
    std::string what;
    int on = 0;
    if (!(w >> what >> on) || on != track()) return {};
    std::remove(path.c_str());
    std::string rest;
    std::getline(w >> std::ws, rest);
    return what + " " + rest;
}

void start(ps2::Cpu &c, std::uint32_t player) {
    const std::uint32_t state = guest::rd<std::uint32_t>(player + 4) + 0x40u;  // the car's CarState: Position +0x20, BodyMatrix +0x50 (its first row: forward)
    float pos[3], fwd[3];
    for (std::uint32_t k = 0; k < 3; ++k) pos[k] = guest::rd<float>(state + 0x20u + 4u * k), fwd[k] = guest::rd<float>(state + 0x50u + 4u * k);
    const float flat = std::max(0.01f, std::hypot(fwd[0], fwd[1]));
    const float eye[3] = {pos[0] - fwd[0] / flat * 8.0f, pos[1] - fwd[1] / flat * 8.0f, pos[2] + 2.5f}, look[3] = {pos[0], pos[1], pos[2] + 0.6f};
    free_cam::enter(c, player, free_cam::Options{}, eye, look);
    ps2::set_pad_capture(true, kSelect | kR1);  // (the colours' swap and the report work as in the car)
    g_flying = true, g_releasing = false, g_held = 0xFFFF;
    std::fprintf(stderr, "[studio] the camera\n");
}

void stop(ps2::Cpu &c) {
    if (!g_flying) return;
    free_cam::leave(c);
    g_flying = false, g_releasing = true, g_aim = false;
    light_texture(0);
    hud_label::set_editor({});
    std::fprintf(stderr, "[studio] the car\n");
}

}  // namespace

// (for test runs) NFS_STUDIO_SESSION=1: every race opens in the studio's camera
const bool g_always = [] { const char *e = std::getenv("NFS_STUDIO_SESSION"); return e && *e == '1'; }();
void set_session(bool on) { g_session = on, g_started = false; }
bool session() { return g_session; }

void tick(ps2::Cpu &c) {
    std::uint16_t now = ps2::host_buttons();
    for (const ps2::Press &p : ps2::g_options.presses)  // (--press / --axis, for runs without a controller)
        if (ps2::frame_count() >= p.frame && ps2::frame_count() < p.frame + p.frames) now = static_cast<std::uint16_t>(now | p.buttons);
    if (g_releasing && !now) g_releasing = false, ps2::set_pad_capture(false);
    if (g_always) g_session = true;
    if (!g_session && !g_flying) return;
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index()), race = guest::rd<std::uint32_t>(game::pRaceCoordinator);
    const bool running = native::modern_mode::on() && player && guest::rd<std::uint32_t>(player + 4) && race && guest::rd<std::int32_t>(race) == 3;
    if (g_flying && (!g_session || !running || player != free_cam::player() || !free_cam::ours(free_cam::mover_of(player)))) stop(c);
    if (!race) g_started = false, g_view = -1, g_pool.clear();  // (the next one opens in the camera again)
    if (!running) {
        g_held = now;
        return;
    }
    const std::uint16_t pressed = static_cast<std::uint16_t>(now & ~g_held);
    g_held = now;
    if (!g_flying) {
        const std::uint32_t menu = guest::rd<std::uint32_t>(game::pPauseMenu);
        if (free_cam::active() || (menu && guest::rd<std::uint32_t>(menu) != 0)) return;  // (photo mode has the camera, or the pause menu is open)
        const std::string wish = take_request();
        if (!g_started || (pressed & kL3) || !wish.empty()) g_started = true, start(c, player);
        if (wish.rfind("go ", 0) == 0) go_to(c, player, views(), std::atoi(wish.c_str() + 3));
        if (wish.rfind("save ", 0) == 0) save_view(player, wish.substr(5));
        return;
    }
    if (pressed & kL3) return stop(c);
    if (pressed & kTriangle) g_help = !g_help;
    const std::string wish = take_request();
    std::uint64_t pad = ps2::edit_pad();
    for (const ps2::AxisPress &a : ps2::g_options.axis_presses)
        if (ps2::frame_count() >= a.frame && ps2::frame_count() < a.frame + a.frames) {
            const int shift = a.axis == 0 ? 32 : a.axis == 1 ? 40 : a.axis == 2 ? 16 : 24;
            pad = (pad & ~(0xFFull << shift)) | (static_cast<std::uint64_t>(a.value) << shift);
        }
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last{};
    const Clock::time_point t = Clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(t - last).count(), 0.0f, 0.1f);
    last = t;
    if (now & (kUp | kDown)) free_cam::set_fov(free_cam::fov() + ((now & kDown) ? kFovRate : -kFovRate) * dt);
    free_cam::Move m;
    m.lx = stick(pad, 16), m.ly = stick(pad, 24), m.rx = stick(pad, 32), m.ry = stick(pad, 40);
    m.rise = ((now & kR2) ? 1.0f : 0.0f) - ((now & kL2) ? 1.0f : 0.0f);
    static bool slow = false;
    if ((pressed & kSquare) && !g_aim) slow = !slow;
    m.speed = (now & kL1) ? kFast : slow ? kSlow : 1.0f;
    float eye[3], dir[3], was[3], look[3];
    free_cam::get(was, look);
    free_cam::fly(m, eye, dir);
    // not through the ground: looked for from just over the higher of the two places (a fast flight goes metres a frame)
    const float ground = track_editor::ground_below(eye[0], eye[1], std::max(was[2], eye[2]) + 3.0f, 60.0f);
    if (ground > -1e29f && eye[2] < ground + 0.4f) {
        eye[2] = ground + 0.4f;
        for (int k = 0; k < 3; ++k) look[k] = eye[k] + dir[k] * 20.0f;
        free_cam::set(eye, look);
    }
    if (pressed & kCircle) g_aim = !g_aim;
    track_editor::Texel on;
    if (g_aim) {
        on = track_editor::texture_at(eye, dir);
        if ((pressed & kCross) && on.hash) pick_texture(on), g_aim = false, g_glow_until = t + std::chrono::milliseconds(700);
        else if ((pressed & kSquare) && on.hash) pool_texture(on);
    } else if (pressed & kCross) {
        save_view(player, {});
    }
    std::vector<std::uint32_t> pool;
    if (g_aim)
        for (const track_editor::Texel &q : g_pool) pool.push_back(q.hash);
    if (g_aim || t >= g_glow_until) light_texture(on.hash, pool.data(), pool.size());  // (a picked one glows a moment longer, then its own colours show)
    if (wish.rfind("save ", 0) == 0) save_view(player, wish.substr(5));
    if (wish.rfind("go ", 0) == 0) go_to(c, player, views(), std::atoi(wish.c_str() + 3));
    if (pressed & (kLeft | kRight)) {
        const std::vector<View> list = views();
        const int n = static_cast<int>(list.size());
        if (n == 0) note("No spots saved here yet");
        else go_to(c, player, list, g_view < 0 || g_view >= n ? ((pressed & kRight) ? 0 : n - 1) : (g_view + ((pressed & kRight) ? 1 : n - 1)) % n);
    }
    hud_label::Editor e;  // (the help line alone; set every tick)
    if (g_help)
        e.help = "L3 DRIVE  O PICK A TEXTURE  X SAVE SPOT  DPAD SPOTS  L1 FAST";  // (64 letters show)
    if (g_aim) {
        e.cross = true, e.aimed = on.hash != 0;
        std::string name = on.name;
        for (char &ch : name) ch = ch == '_' ? ' ' : static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        const bool in = std::any_of(g_pool.begin(), g_pool.end(), [&](const track_editor::Texel &q) { return q.hash == on.hash; });
        e.help = on.hash ? name + (in ? "   SQUARE OUT" : "   SQUARE ADD") + (g_pool.empty() ? "  X PICK" : "  X ONLY THIS") + "  O BACK" : "NOTHING THERE   O BACK";
        if (!g_pool.empty()) e.help += "   POOL " + std::to_string(g_pool.size());
    }
    if (t < g_note_until) e.help = g_note;
    hud_label::set_editor(e);
}

}  // namespace native::studio_cam
