// Photo mode and the debug free cam (H119, the lead 2026-11-26: "build a free cam mode like the modern games have so that
// we can use it for both debug testing and as a feature of the game to capture screenshots"). Modern mode only: Original
// never gets the item, the keys or the camera.
//
// PHOTO MODE in the pause menu (the lead: "lets add it as a menu item? it would mean expanding the pause menu screen, the
// debug option in the pause menu would need to be moved down one place in the beta"). The pause menu (screen PAUSE_MAIN,
// 0x605D2BF1 in both builds) is text objects MENUITEM_n 31 GS pixels apart over a panel (a bitmap, z 10, scaled from a
// 16-pixel texture) with a bar under the list and dark stripes on every other row. The beta: Resume 155 .. Exit (MENUITEM_6,
// LanguageID 200008) 310, the bar 345, Debug (MENUITEM_7, 200007) 354 under it. The release: Exit is MENUITEM_7 at 336,
// Debug MENUITEM_8 hidden at 387, the bar 373. The game builds the menu from the screen's text objects MENUITEM_0..15
// (FlailerMenu::FlailerMenu), in that order: up / down walk the list. So PHOTO MODE is a copy of Exit's text one row
// under it (our memory: kPhotoObjects), named as the first free MENUITEM (beta 8, release 9), our words (LanguageID 0);
// Debug and the bar move one row down, the panel grows one row (ScaleY + 31 / 16), a stripe is added when the row is a
// striped one (the beta's). After the game's constructor our item's node is moved in front of Debug's in the menu's list,
// so the order on screen is the order of the list. Debug keeps its hash: the game's own case still opens PAUSE_DEBUG.
// One player only (split screen: no item). Picked (PauseMenu::MenuCallback, MENUITEM_SELECT with our hash: the game's own
// switch ignores it): photo mode at the next tick.
//
// Photo mode: the pause menu stays up underneath (its pause, its mute); the camera is the free camera (free_cam.cpp), the
// HUD / map / pause menu (FlailerRenderManager::RenderLayer) / mirror / handling label hidden, the game sees no controller
// (ps2::set_pad_capture; the sticks come through ps2::edit_pad). It starts behind the player's car.
//   left stick move, right stick look, L2 / R2 down / up, L3 the speed (slow, normal, fast)
//   D-pad left / right roll, up / down the field of view (narrower / wider)
//   cross the screenshot (ps2::QuickKey::screenshot, PS2_SCREENSHOT_DIR), our help line off 0.15 s before it, 0.4 s after
//   circle the help line on / off; triangle back to the pause menu (the race camera back) - as the game's own menus (the lead,
//   2026-12-28: "photo mode exits by circle and not triangle, it is inconsistent with the game"; circle is the game's Help)
//   select the next view, for a before / after (the lead, 2026-12-25, for the release's video): as set (the player's own
//   shape and ray tracing), ORIGINAL (4:3, the PS2's 512 x 448 pixels, ray tracing off), TODAY at 4:3, 16:9, 21:9 and 32:9
//   (the window keeps its size: the picture boxed in it), ORIGINAL | TODAY (16:9, the left half at the PS2's pixels - one
//   picture, so both halves have the same ray tracing), then as set again
//   Leaving photo mode puts the player's own shape back. Display only (port::set_aspect, ps2::set_compare_look, the live
//   ray tracing switch)
// THE PS BUTTON (the Xbox / Guide one; ps2::host_ps_button), everywhere in Modern mode (the lead, 2026-12-25: "not just photo
// mode"; then "cant it just change the car?"; then "map this RT only split screen to the ps button"): the cars' reflections
// traced -> the game's own -> SPLIT (the game's left of the picture's middle, traced right of it, a thin line between:
// set_reflect_split, compare look 3) -> traced. Live, the Graphics menu's Reflections row's switch (not written to its
// settings); the world's traced light left as it is. Nothing in ORIGINAL (all ray tracing off there).
// The eye stays within 25 units of the car and above the scenery under it (the editor's pick: reads only). F3 (a test key)
// opens it outside the pause menu too: then the world is paused (TweakerPauseWorld) and the sounds muted for it.
//
// The debug free cam (F10, host/window.cpp): the same camera with the world running (the AI, cops, traffic, the car from
// outside). The first controller keeps driving the car; the keyboard and the mouse fly the camera (W A S D, Q E down / up,
// shift faster, mouse look, F follows the car: the camera keeps its offset to it). No range, no ground limit. Its camera is
// the view the game culls the scenery for and the sound listener (free_cam.cpp): never in a check.
//
// NFS_PHOTO_SCRIPT="<frame>[-<frame>]:<what>[=<value>] ..." (test runs without a controller): `enter` (as F3), buttons
// (cross circle triangle l3 up down left right l2 r2 select ps) held over those frames (one frame: two), sticks lx ly rx ry =
// 0..255 (128 centre) over those frames; `freecam` (as F10), the free cam's keys w a s d q e. NFS_PHOTO_LOG=1: the pause
// menu's items in their order when it is built.

#include "photo_mode.hpp"
#include "paths.hpp"

#include "car_changer.hpp"
#include "free_cam.hpp"
#include "gpu_renderer.hpp"
#include "hud_label.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "players.hpp"
#include "release_build.hpp"
#include "track_editor.hpp"
#include "port/widescreen.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace native::photo_mode {

namespace {

// ---- the pause menu's item ----

constexpr std::uint32_t kPauseMain = 0x605D2BF1u;                // PAUSE_MAIN's screen hash (both builds)
constexpr std::uint32_t kBarTexture = 0xE5F201A7u, kFillTexture = 0xE2A5C626u;  // the bar under the list; the panel / stripes
constexpr float kRow = 31.0f, kTexel = 16.0f;                     // the rows' spacing; the fill texture's height
constexpr std::uint32_t kText = native::modern_memory::kPhotoObjects, kStripe = kText + 0x100u;
constexpr std::uint32_t kMenuItemSelect = 1;  // ScreenMessage MENUITEM_SELECT

std::uint32_t hash_of(const char *text) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (const char *p = text; *p; ++p) h = h * 33u + static_cast<std::uint8_t>(*p);
    return h;
}

float ldf(std::uint32_t a) { return guest::rd<float>(a); }
void stf(std::uint32_t a, float v) { ps2::st32(a, std::bit_cast<std::uint32_t>(v)); }

std::uint32_t g_item_hash = 0;  // our item's MENUITEM hash (0: not added)
std::uint32_t g_debug_hash = 0;  // the Debug item's
std::uint32_t g_exit_hash = 0;   // the Exit item's (ours goes in front of it)
// what add_item changed, for take_item: the screen, Debug, the bar, the panel, the stripe added
std::uint32_t g_screen = 0, g_debug_obj = 0, g_bar = 0, g_panel = 0;
bool g_stripe = false;
bool g_reentry_ctor = false;
bool g_want = false;  // picked: photo mode at the next tick

std::uint32_t guest_call(ps2::Cpu &c, std::uint32_t fn, std::uint32_t a0) {
    const ps2::Cpu saved = c;
    std::uint32_t r = 0;
    {
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(a0);
        ps2::call(c, fn, 32);
        r = c.r[2].w[0];
    }
    c = saved;
    return r;
}

bool one_player() { return guest::rd<std::int32_t>(game::Player_NumPlayers) == 1; }

// a copy of object `from` (size bytes) at `to`, renamed, `dy` lower, appended to the screen's list
void clone(std::uint32_t screen, std::uint32_t from, std::uint32_t size, std::uint32_t to, const char *name, std::uint32_t group, float dy) {
    for (std::uint32_t k = 0; k < size; ++k) ps2::st8(to + k, guest::rd<std::uint8_t>(from + k));
    ps2::st32(to + 0x08, hash_of(name));
    for (std::uint32_t k = 0; k < 24; ++k) ps2::st8(to + 0x10 + k, k < std::strlen(name) ? static_cast<std::uint8_t>(name[k]) : 0);
    ps2::st32(to + 0x0C, group);
    ps2::st32(to + 0x2C, 0);  // pFlailerStrip: its own, made when it is first drawn
    ps2::st8(to + 0x2B, 1);   // DirtyFlag
    stf(to + 0x34, ldf(from + 0x34) + dy);  // TopLeftY
    const std::uint32_t head = screen + 0x20, last = guest::rd<std::uint32_t>(head + 4);
    ps2::st32(to, head), ps2::st32(to + 4, last);
    ps2::st32(last, to), ps2::st32(head + 4, to);
    ps2::st16(screen + 0x1C, static_cast<std::uint16_t>(guest::rd<std::int16_t>(screen + 0x1C) + 1));  // NumObjects
}

void move_y(std::uint32_t o, float dy) {
    stf(o + 0x34, ldf(o + 0x34) + dy);
    ps2::st8(o + 0x2B, 1);
}

bool linked(std::uint32_t screen, std::uint32_t object) {
    const std::uint32_t head = screen + 0x20;
    for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n)
        if (o == object) return true;
    return false;
}

void unlink(std::uint32_t screen, std::uint32_t o) {
    const std::uint32_t p = guest::rd<std::uint32_t>(o + 4), nx = guest::rd<std::uint32_t>(o);
    ps2::st32(p, nx), ps2::st32(nx + 4, p);
    ps2::st16(screen + 0x1C, static_cast<std::uint16_t>(guest::rd<std::int16_t>(screen + 0x1C) - 1));  // NumObjects
}

// the item out again (a split screen race with the 1 player race's screen still loaded): the layout as the game had it
void take_item(ps2::Cpu &c) {
    const std::uint32_t screen = guest_call(c, game::FindFlailerScreen, kPauseMain);
    if (!screen || screen != g_screen || !linked(screen, kText)) return;
    unlink(screen, kText);
    if (g_stripe && linked(screen, kStripe)) unlink(screen, kStripe);
    if (g_debug_obj) move_y(g_debug_obj, -kRow);
    move_y(g_bar, -kRow);
    stf(g_panel + 0x3C, ldf(g_panel + 0x3C) - kRow / kTexel);
    ps2::st8(g_panel + 0x2B, 1);
    g_item_hash = 0;
    std::fprintf(stderr, "[photo] PHOTO MODE taken out of the pause menu (more than one player)\n");
}

// the item into PAUSE_MAIN's objects, once per loaded screen (its list is looked through for our text)
void add_item(ps2::Cpu &c) {
    const std::uint32_t screen = guest_call(c, game::FindFlailerScreen, kPauseMain);
    if (!screen) return;
    const std::uint32_t head = screen + 0x20;
    std::uint32_t exit = 0, debug = 0, bar = 0, panel = 0;
    std::vector<std::uint32_t> stripes, items;
    bool have[16] = {};
    for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n) {
        if (o == kText) {
            g_item_hash = guest::rd<std::uint32_t>(kText + 0x08);
            return;  // there already
        }
        const std::uint8_t type = guest::rd<std::uint8_t>(o + 0x28);
        const std::uint32_t h = guest::rd<std::uint32_t>(o + 0x08);
        for (int k = 1; k < 16; ++k)
            if (h == hash_of(("MENUITEM_" + std::to_string(k)).c_str())) have[k] = true, items.push_back(o);
        if (type == 2 && guest::rd<std::uint32_t>(o + 0x50) == kBarTexture) bar = o;
        if (type == 2 && guest::rd<std::uint32_t>(o + 0x50) == kFillTexture && guest::rd<std::int8_t>(o + 0x2A) == 10) panel = o;
        if (type == 2 && guest::rd<std::uint32_t>(o + 0x50) == kFillTexture && guest::rd<std::int8_t>(o + 0x2A) == 1) stripes.push_back(o);
    }
    // (by place: the items' LanguageIDs are set later, PauseMenu::Activate) Exit the lowest item above the bar, Debug the
    // one under it
    for (const std::uint32_t o : items) {
        if (!bar) break;
        const float y = ldf(o + 0x34);
        if (y < ldf(bar + 0x34) && (!exit || y > ldf(exit + 0x34))) exit = o;
        if (y > ldf(bar + 0x34)) debug = o;
    }
    int free_item = 0;
    for (int k = 1; k < 16 && !free_item; ++k)
        if (!have[k]) free_item = k;
    if (!exit || !bar || !panel || !free_item) {
        std::fprintf(stderr, "[photo] the pause menu's layout not found (exit %08X bar %08X panel %08X item %d): no PHOTO MODE\n", exit, bar, panel, free_item);
        return;
    }
    const std::string name = "MENUITEM_" + std::to_string(free_item);
    // the text: Exit's FlailerTextChunk (0x64 bytes and its String), our own words (LanguageID 0: the String is drawn)
    clone(screen, exit, 0x64, kText, name.c_str(), hash_of((name + "_GROUP").c_str()), kRow);
    const char kWords[] = "Photo Mode";  // (as the other items: mixed case)
    const std::uint32_t room = std::max<std::uint32_t>(guest::rd<std::uint32_t>(exit + 0x54), sizeof kWords);
    ps2::st32(kText + 0x54, room);  // MaxChars
    ps2::st32(kText + 0x60, 0);     // LanguageID
    for (std::uint32_t k = 0; k < room + 1 && 0x64 + k < 0x100; ++k) ps2::st8(kText + 0x64 + k, k < sizeof kWords ? static_cast<std::uint8_t>(kWords[k]) : 0);
    g_item_hash = hash_of(name.c_str());
    g_debug_hash = debug ? guest::rd<std::uint32_t>(debug + 0x08) : 0;
    // the row's stripe when the rows two above have one (the stripes are on every other row)
    const float row_y = ldf(kText + 0x34);
    bool striped = false, above = false;
    std::uint32_t pattern = 0;
    for (const std::uint32_t s : stripes) {
        const float sy = ldf(s + 0x34) - row_y;
        if (std::fabs(sy - 2.0f) < 4.0f) striped = true;
        if (std::fabs(sy + 2.0f * kRow - 2.0f) < 4.0f) above = true, pattern = s;
    }
    g_stripe = above && !striped;
    if (g_stripe) clone(screen, pattern, 0x90, kStripe, "NONAME", guest::rd<std::uint32_t>(pattern + 0x0C), 2.0f * kRow);
    // (the lead, 2026-12-22: "move photo mode to above the exit to main menu button") Photo Mode takes Exit's row, Exit the new row under it;
    // the menu's list in the same order (flailer_menu_ctor below)
    move_y(kText, -kRow), move_y(exit, kRow);
    g_exit_hash = guest::rd<std::uint32_t>(exit + 0x08);
    g_screen = screen, g_debug_obj = debug, g_bar = bar, g_panel = panel;
    // Debug and the bar one row down, the panel one row longer
    if (debug) move_y(debug, kRow);
    move_y(bar, kRow);
    stf(panel + 0x3C, ldf(panel + 0x3C) + kRow / kTexel);
    ps2::st8(panel + 0x2B, 1);
    std::fprintf(stderr, "[photo] PHOTO MODE added to the pause menu (%s at y %.0f%s; Debug %08X moved down)\n", name.c_str(), static_cast<double>(row_y),
                 above && !striped ? ", a stripe" : "", g_debug_hash);
}

// ---- photo mode and the debug free cam ----

constexpr std::uint16_t kL3 = 1u << 1, kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7, kL2 = 1u << 8, kR2 = 1u << 9;
constexpr std::uint16_t kTriangle = 1u << 12, kCircle = 1u << 13, kCross = 1u << 14, kSelect = 1u << 0;
constexpr float kRange = 25.0f, kClearance = 0.4f;  // around the car; above the ground
constexpr float kRollRate = 1.0f, kFovRate = 30.0f;  // radians / s, degrees / s
constexpr float kSpeeds[3] = {0.25f, 1.0f, 3.0f};

enum class Mode { off, photo, debug };
Mode g_mode = Mode::off;
bool g_releasing = false;  // photo mode left: the pad kept from the game until every button is up
bool g_help = true;
int g_speed = 1;
// the screenshot: asked for at g_shot_at, our help line off from the press until g_shot_end (the drawing thread presents a
// few frames behind the game: hidden for 3 frames it was still in the picture)
std::chrono::steady_clock::time_point g_shot_at{}, g_shot_end{};
bool g_shot_asked = true;
std::uint16_t g_held = 0;
bool g_follow = false;
float g_car_last[3] = {};

// Select's views (above): aspect 0 the player's own; look ps2::set_compare_look's; original: ray tracing off
struct View {
    const char *name;
    float aspect;
    std::uint32_t look;
    bool original;
};
constexpr View kViews[] = {{"AS SET", 0.0f, 0, false},           {"ORIGINAL", 4.0f / 3, 1, true},     {"TODAY 4:3", 4.0f / 3, 0, false},
                           {"TODAY 16:9", 16.0f / 9, 0, false},  {"TODAY 21:9", 64.0f / 27, 0, false}, {"TODAY 32:9", 32.0f / 9, 0, false},
                           {"ORIGINAL | TODAY", 16.0f / 9, 2, false}};
constexpr int kViewCount = static_cast<int>(sizeof kViews / sizeof kViews[0]);
int g_view = 0;
float g_own_aspect = 0.0f;  // (at photo mode's start)
bool g_rt = false;  // the views' ray tracing: at photo mode's start what the run has
bool g_split = false;  // the PS button's SPLIT (above)
std::uint32_t view_look() { return g_mode == Mode::photo ? kViews[g_view].look : 0u; }
void show_view(int v) {
    const View &w = kViews[v];
    native::port::set_aspect(w.aspect > 0.0f ? w.aspect : g_own_aspect);
    ps2::set_compare_look(w.look != 0 || !g_split ? w.look : 3u);  // (the split's line where the view draws none of its own)
    native::set_live("NFS_RT", g_rt && !w.original);  // (false without ray tracing in this run: nothing to change)
    std::fprintf(stderr, "[photo] view %s\n", w.name);
}

// NFS_PHOTO_SCRIPT (above)
struct Step {
    std::uint64_t from = 0, to = 0;
    std::string what;
    int value = 0;
};
const std::vector<Step> &script() {
    static const std::vector<Step> steps = [] {
        std::vector<Step> v;
        const char *e = std::getenv("NFS_PHOTO_SCRIPT");
        std::istringstream in(e ? e : "");
        for (std::string w; in >> w;) {
            const std::size_t colon = w.find(':');
            if (colon == std::string::npos) continue;
            Step s;
            const std::string frames = w.substr(0, colon);
            const std::size_t dash = frames.find('-');
            s.from = std::strtoull(frames.c_str(), nullptr, 10);
            s.to = dash == std::string::npos ? s.from + 1 : std::strtoull(frames.c_str() + dash + 1, nullptr, 10);
            s.what = w.substr(colon + 1);
            if (const std::size_t eq = s.what.find('='); eq != std::string::npos) s.value = std::atoi(s.what.c_str() + eq + 1), s.what.resize(eq);
            v.push_back(s);
        }
        return v;
    }();
    return steps;
}
bool scripted(const char *what, int *value = nullptr) {
    const std::uint64_t f = ps2::frame_count();
    for (const Step &s : script())
        if (f >= s.from && f <= s.to && s.what == what) {
            if (value) *value = s.value;
            return true;
        }
    return false;
}

float stick(std::uint32_t v) {
    const float f = (static_cast<float>(v) - 128.0f) / 127.0f;
    return f > -0.12f && f < 0.12f ? 0.0f : std::clamp(f, -1.0f, 1.0f);
}

bool paused() {
    const std::uint32_t menu = guest::rd<std::uint32_t>(game::pPauseMenu);
    return menu && guest::rd<std::uint32_t>(menu) != 0;  // (PauseMenu::State: ePAUSE_NOT_PAUSED 0)
}

void car_position(std::uint32_t car, float pos[3], float fwd[3]) {
    const std::uint32_t st = car + 0x40u;  // CarState: Position +0x20, BodyMatrix +0x50 (rows: forward, left, up)
    for (std::uint32_t k = 0; k < 3; ++k) pos[k] = ldf(st + 0x20u + 4u * k), fwd[k] = ldf(st + 0x50u + 4u * k);
}

void set_help(const std::string &text) {
    hud_label::Editor e;  // (no tools: the help line alone; set every tick, it also keeps the handling label off)
    e.help = text;
    hud_label::set_editor(e);
}

void start_photo(ps2::Cpu &c, std::uint32_t player) {
    const std::uint32_t car = guest::rd<std::uint32_t>(player + 4);
    float pos[3], fwd[3];
    car_position(car, pos, fwd);
    const float flat = std::max(0.01f, std::hypot(fwd[0], fwd[1]));
    const float look[3] = {pos[0], pos[1], pos[2] + 0.6f};
    const float eye[3] = {pos[0] - fwd[0] / flat * 6.0f, pos[1] - fwd[1] / flat * 6.0f, pos[2] + 2.0f};
    free_cam::Options o;
    // (in the pause menu the race is already paused and muted by it: photo mode leaves both alone; F3 outside it pauses
    // the world and mutes itself)
    const bool menu = paused();
    o.pause_world = !menu;
    o.mute = !menu;
    free_cam::enter(c, player, o, eye, look);
    ps2::set_pad_capture(true);
    g_mode = Mode::photo;
    g_view = 0, g_own_aspect = ps2::screen_aspect(), g_rt = native::rt_traced_live();
    g_help = true, g_speed = 1, g_shot_asked = true, g_held = 0xFFFF;  // (what is down now - the cross that picked it - is not a press)
    std::fprintf(stderr, "[photo] photo mode on (%s)\n", menu ? "from the pause menu" : "F3");
}

void stop(ps2::Cpu &c) {
    if (g_mode == Mode::off) return;
    free_cam::leave(c);
    if (g_mode == Mode::photo) {
        g_releasing = true;  // (the capture ends once every button is up)
        if (g_view != 0) show_view(0);
        g_view = 0;
    }
    if (g_mode == Mode::debug) ps2::set_free_cam_mode(false);
    g_mode = Mode::off;
    std::fprintf(stderr, "[photo] the free camera off\n");
}

void tick_photo(std::uint32_t player) {
    std::uint16_t now = ps2::host_buttons();
    std::uint64_t pad = ps2::edit_pad();
    const std::pair<const char *, std::uint16_t> names[] = {{"cross", kCross}, {"circle", kCircle}, {"triangle", kTriangle}, {"l3", kL3}, {"up", kUp},
                                                           {"down", kDown}, {"left", kLeft}, {"right", kRight}, {"l2", kL2}, {"r2", kR2},
                                                           {"select", kSelect}};
    for (const auto &[n, bit] : names)
        if (scripted(n)) now = static_cast<std::uint16_t>(now | bit);
    const std::pair<const char *, int> axes[] = {{"lx", 16}, {"ly", 24}, {"rx", 32}, {"ry", 40}};
    for (const auto &[n, shift] : axes)
        if (int v = 0; scripted(n, &v)) pad = (pad & ~(0xFFull << shift)) | (static_cast<std::uint64_t>(v & 0xFF) << shift);
    const std::uint16_t pressed = static_cast<std::uint16_t>(now & ~g_held);
    g_held = now;
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last{};
    const Clock::time_point t = Clock::now();
    const float dt = last == Clock::time_point{} ? 0.0f : std::clamp(std::chrono::duration<float>(t - last).count(), 0.0f, 0.1f);
    last = t;
    if (pressed & kL3) g_speed = (g_speed + 1) % 3;
    if (pressed & kCircle) g_help = !g_help;
    if ((pressed & kSelect) && !native::release_build()) show_view(g_view = (g_view + 1) % kViewCount);  // (cut E1 / E2, RELEASE_CUTS.md: the video's views not in the release)
    const bool shooting = t < g_shot_end;
    if ((pressed & kCross) && !shooting) {
        g_shot_at = t + std::chrono::milliseconds(150), g_shot_end = t + std::chrono::milliseconds(550);
        g_shot_asked = false;
    }
    if (now & (kLeft | kRight)) free_cam::set_roll(free_cam::roll() + ((now & kRight) ? kRollRate : -kRollRate) * dt);
    if (now & (kUp | kDown)) free_cam::set_fov(free_cam::fov() + ((now & kDown) ? kFovRate : -kFovRate) * dt);
    free_cam::Move m;
    m.lx = stick((pad >> 16) & 0xFF), m.ly = stick((pad >> 24) & 0xFF), m.rx = stick((pad >> 32) & 0xFF), m.ry = stick((pad >> 40) & 0xFF);
    m.rise = ((now & kR2) ? 1.0f : 0.0f) - ((now & kL2) ? 1.0f : 0.0f);
    m.speed = kSpeeds[g_speed];
    float eye[3], dir[3];
    free_cam::fly(m, eye, dir);
    // the range round the car and the ground under the eye
    float pos[3], fwd[3];
    car_position(guest::rd<std::uint32_t>(player + 4), pos, fwd);
    float off[3] = {eye[0] - pos[0], eye[1] - pos[1], eye[2] - pos[2]};
    const float d = std::sqrt(off[0] * off[0] + off[1] * off[1] + off[2] * off[2]);
    if (d > kRange)
        for (int k = 0; k < 3; ++k) eye[k] = pos[k] + off[k] * kRange / d;
    const float ground = track_editor::ground_below(eye[0], eye[1], eye[2] + 3.0f, 60.0f);
    if (ground > -1e29f && eye[2] < ground + kClearance) eye[2] = ground + kClearance;
    const float look[3] = {eye[0] + dir[0] * 20.0f, eye[1] + dir[1] * 20.0f, eye[2] + dir[2] * 20.0f};
    free_cam::set(eye, look);
    // the screenshot: our line off from the press (nothing of ours in the picture)
    if (!g_shot_asked && t >= g_shot_at) g_shot_asked = true, ps2::quick_request(ps2::QuickKey::screenshot);
    char line[240];
    if (native::release_build())  // (cuts E1 - E3: no views, no PS button in the release)
        std::snprintf(line, sizeof line, "L STICK MOVE  R STICK LOOK  L2 R2 DOWN UP  L3 SPEED %s  DPAD ROLL ZOOM %.0f  X PHOTO  O HIDE  TRIANGLE BACK",
                      g_speed == 0 ? "SLOW" : g_speed == 1 ? "NORMAL" : "FAST", static_cast<double>(free_cam::fov()));
    else std::snprintf(line, sizeof line, "SELECT %s  PS REFLECTIONS %s  L STICK MOVE  R STICK LOOK  L2 R2 DOWN UP  L3 SPEED %s  DPAD ROLL ZOOM %.0f  X PHOTO  O HIDE  TRIANGLE BACK",
                  kViews[g_view].name, g_split ? "SPLIT" : native::rt_reflect_live() ? "ON" : "OFF", g_speed == 0 ? "SLOW" : g_speed == 1 ? "NORMAL" : "FAST", static_cast<double>(free_cam::fov()));
    set_help(g_help && t >= g_shot_end ? line : "");
}

void start_debug(ps2::Cpu &c, std::uint32_t player) {
    free_cam::Options o;
    o.pause_world = false, o.mute = false, o.hide_hud = false, o.drop_handlers = true;
    float pos[3], fwd[3];
    car_position(guest::rd<std::uint32_t>(player + 4), pos, fwd);
    const float flat = std::max(0.01f, std::hypot(fwd[0], fwd[1]));
    const float look[3] = {pos[0], pos[1], pos[2] + 0.6f};
    const float eye[3] = {pos[0] - fwd[0] / flat * 8.0f, pos[1] - fwd[1] / flat * 8.0f, pos[2] + 3.0f};
    free_cam::enter(c, player, o, eye, look);
    g_mode = Mode::debug;
    g_follow = false;
    for (int k = 0; k < 3; ++k) g_car_last[k] = pos[k];
}

void tick_debug(std::uint32_t player) {
    ps2::FreeCamInput in = ps2::free_cam_input();
    in.forward += (scripted("w") ? 1 : 0) - (scripted("s") ? 1 : 0), in.right += (scripted("d") ? 1 : 0) - (scripted("a") ? 1 : 0);
    in.up += (scripted("e") ? 1 : 0) - (scripted("q") ? 1 : 0);
    if (in.follow) g_follow = !g_follow;
    float pos[3], fwd[3];
    car_position(guest::rd<std::uint32_t>(player + 4), pos, fwd);
    float eye[3], look[3];
    free_cam::get(eye, look);
    if (g_follow)  // (the camera keeps its offset to the car)
        for (int k = 0; k < 3; ++k) eye[k] += pos[k] - g_car_last[k], look[k] += pos[k] - g_car_last[k];
    for (int k = 0; k < 3; ++k) g_car_last[k] = pos[k];
    // the mouse turns the view by its counts (0.0025 rad a count), then the keys move it
    const float dx = look[0] - eye[0], dy = look[1] - eye[1], dz = look[2] - eye[2];
    const float yaw = std::atan2(dy, dx) - static_cast<float>(in.mouse_x) * 0.0025f;
    const float pitch = std::clamp(std::atan2(dz, std::sqrt(dx * dx + dy * dy)) - static_cast<float>(in.mouse_y) * 0.0025f, -1.5f, 1.5f);
    const float to[3] = {eye[0] + std::cos(pitch) * std::cos(yaw) * 20.0f, eye[1] + std::cos(pitch) * std::sin(yaw) * 20.0f, eye[2] + std::sin(pitch) * 20.0f};
    free_cam::set(eye, to);
    free_cam::Move m;
    m.ly = static_cast<float>(-in.forward), m.lx = static_cast<float>(in.right), m.rise = static_cast<float>(in.up), m.speed = in.fast ? 4.0f : 1.0f;
    float e[3], d[3];
    free_cam::fly(m, e, d);
}

// ---- the car tester (H119 part 4, the lead: "I think we can make it into a tester by itself"; "cant it just load in the R1
// and swap the car???") ----
//
// NFS_CAR_TESTER=<dir> (Modern mode; scripts/car_tester.py runs it). ONE run for every car and view: once the race is
// RACING and the car has stood for NFS_CAR_TESTER_SETTLE frames (180), photo mode on (the world paused, nothing of ours
// drawn), the camera at each pose of NFS_CAR_POSES (default ../../tuning/car_angles.txt: scripts/car_angles.py, the lead's
// 14 angles in the car's frame) in turn, and at each pose every view of NFS_CAR_TESTER_VIEWS (native,texture,uv: the
// renderer's car view, switched live: gpu_renderer::set_car_view), NFS_CAR_TESTER_WAIT frames (20) for the picture to
// settle (streaming; the ray-traced history with NFS_RT) before each screenshot <dir>/<view>/car<NNN>_<pose>.png. Then the
// next car of NFS_CAR_TESTER_CARS ("0 21 122": the in-race car changer's swap, car_changer.cpp - the race again in it, its
// first offered skin; the first car is the race's own) - and after the last the game ends.
struct Pose {
    std::string name;
    float eye[3], look[3], fov, roll;
};
struct Tester {
    std::string dir;
    std::vector<Pose> poses;
    std::vector<int> cars;
    std::vector<std::pair<std::string, int>> views;  // name, car view
    int settle = 180, wait = 20;
    std::size_t car = 0;
    std::uint64_t racing_since = 0, next_at = 0, car_started = 0;
    int shot = -1;          // pose * views + view on screen (-1: the car not started)
    bool asked = false, done = false, swapping = false;
};
Tester &tester() {
    static Tester t = [] {
        Tester t;
        const char *d = std::getenv("NFS_CAR_TESTER");
        if (!d || !*d) return t;
        t.dir = d;
        if (const char *v = std::getenv("NFS_CAR_TESTER_SETTLE")) t.settle = std::max(1, std::atoi(v));
        if (const char *v = std::getenv("NFS_CAR_TESTER_WAIT")) t.wait = std::max(2, std::atoi(v));
        {
            std::istringstream in(std::getenv("NFS_CAR_TESTER_CARS") ? std::getenv("NFS_CAR_TESTER_CARS") : "");
            for (int car; in >> car;) t.cars.push_back(car);
        }
        {
            std::string list = std::getenv("NFS_CAR_TESTER_VIEWS") ? std::getenv("NFS_CAR_TESTER_VIEWS") : "native";
            std::replace(list.begin(), list.end(), ',', ' ');
            std::istringstream in(list);
            for (std::string v; in >> v;)
                if (v == "native" || v == "texture" || v == "uv") t.views.push_back({v, v == "native" ? 0 : v == "texture" ? 1 : 2});
            if (t.views.empty()) t.views.push_back({"native", 0});
        }
        const char *file = std::getenv("NFS_CAR_POSES");
        std::ifstream in(file && *file ? file : native::paths::data("tuning/car_angles.txt"));
        for (std::string line; std::getline(in, line);) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream l(line);
            Pose p;
            if (l >> p.name >> p.eye[0] >> p.eye[1] >> p.eye[2] >> p.look[0] >> p.look[1] >> p.look[2] >> p.fov >> p.roll) t.poses.push_back(p);
        }
        std::fprintf(stderr, "[tester] the car tester: %zu cars, %zu poses, %zu views, pictures into %s\n", t.cars.size(), t.poses.size(), t.views.size(), t.dir.c_str());
        if (t.poses.empty()) t.done = true;
        return t;
    }();
    return t;
}

// the pose in the car's frame -> the world: position + forward f + left l + up u (CarState BodyMatrix rows)
void place(std::uint32_t car, const Pose &p) {
    const std::uint32_t st = car + 0x40u;
    float pos[3], row[3][3];
    for (std::uint32_t k = 0; k < 3; ++k) {
        pos[k] = ldf(st + 0x20u + 4u * k);
        for (std::uint32_t r = 0; r < 3; ++r) row[r][k] = ldf(st + 0x50u + 0x10u * r + 4u * k);
    }
    float eye[3], look[3];
    for (int k = 0; k < 3; ++k) {
        eye[k] = pos[k] + p.eye[0] * row[0][k] + p.eye[1] * row[1][k] + p.eye[2] * row[2][k];
        look[k] = pos[k] + p.look[0] * row[0][k] + p.look[1] * row[1][k] + p.look[2] * row[2][k];
    }
    free_cam::set(eye, look);
    ps2::st32(game::DebugCameraFov, std::bit_cast<std::uint32_t>(p.fov));
    free_cam::set_roll(p.roll);
}

void stop(ps2::Cpu &c);

void tick_tester(ps2::Cpu &c, std::uint32_t player) {
    Tester &t = tester();
    if (t.done) return;
    const std::uint64_t f = ps2::frame_count();
    const std::uint32_t rc = guest::rd<std::uint32_t>(game::pRaceCoordinator);
    const int wanted = t.car < t.cars.size() ? t.cars[t.car] : native::car_changer::player_car();
    if (std::getenv("NFS_PHOTO_LOG") && f % 120 == 0)
        std::fprintf(stderr, "[tester] frame %llu: race state %d, the player's car %d (wanted %d), shot %d, swapping %d, world paused %u\n",
                     static_cast<unsigned long long>(f), rc ? guest::rd<std::int32_t>(rc) : -1, native::car_changer::player_car(), wanted, t.shot,
                     t.swapping ? 1 : 0, guest::rd<std::uint32_t>(game::TweakerPauseWorld));
    if (t.shot < 0) {
        if (!rc || guest::rd<std::int32_t>(rc) != 3) {  // (RCSTATE_RACE_IN_PROGRESS)
            t.racing_since = 0;
            // the race again after a swap starts with the camera fly-by (RCSTATE_CAMERA_FLYBY 1), which waits for a button:
            // cross pressed (the runtime's scripted presses, as --press) every second while it shows
            if (rc && guest::rd<std::int32_t>(rc) == 1 && f % 60 == 0) ps2::g_options.presses.push_back(ps2::Press{f + 1, 3, static_cast<std::uint16_t>(kCross)});
            return;
        }
        if (native::car_changer::player_car() != wanted) {  // the next car: the changer's swap (the race again)
            if (!t.swapping) {
                t.swapping = true;
                if (g_mode != Mode::off) stop(c);
                native::car_changer::change_car(c, wanted);
            }
            return;
        }
        t.swapping = false;
        if (!t.racing_since) t.racing_since = f;
        if (f < t.racing_since + static_cast<std::uint64_t>(t.settle)) return;
        if (g_mode == Mode::off) start_photo(c, player);
        t.car_started = f;
        t.shot = 0, t.asked = false, t.next_at = f + static_cast<std::uint64_t>(t.wait);
    }
    const std::size_t nv = t.views.size(), pose = static_cast<std::size_t>(t.shot) / nv, view = static_cast<std::size_t>(t.shot) % nv;
    set_help("");  // (nothing of ours in the pictures)
    native::set_car_view(t.views[view].second);
    place(guest::rd<std::uint32_t>(player + 4), t.poses[pose]);
    if (f < t.next_at) return;
    if (!t.asked) {
        char car[16];
        std::snprintf(car, sizeof car, "car%03d", wanted);
        const std::string path = t.dir + "/" + t.views[view].first + "/" + car + "_" + t.poses[pose].name + ".png";
        ps2::screenshot_as(path);
        t.asked = true, t.next_at = f + 3;  // (the picture is taken at the next frame's boundary)
        return;
    }
    // the next view at this pose (the camera stays: only the drawing changes - a few frames), or the next pose
    if (++t.shot < static_cast<int>(t.poses.size() * nv)) {
        t.asked = false;
        t.next_at = f + static_cast<std::uint64_t>(static_cast<std::size_t>(t.shot) % nv ? 4 : t.wait);
        return;
    }
    native::set_car_view(0);
    std::fprintf(stderr, "[tester] car %d: %zu pictures in %.1f s of game time (%llu frames)\n", wanted, t.poses.size() * nv,
                 static_cast<double>(f - t.car_started) / 60.0, static_cast<unsigned long long>(f - t.car_started));
    t.shot = -1, t.racing_since = 0;
    if (++t.car >= std::max<std::size_t>(t.cars.size(), 1)) {
        t.done = true;
        std::fprintf(stderr, "[tester] done\n");
    }
}

}  // namespace

bool active() { return g_mode == Mode::photo; }
std::uint32_t item_text() { return kText; }

bool menu_ctor(ps2::Cpu &c) {
    if (g_reentry_ctor || !native::modern_mode::on()) return false;
    const std::uint32_t parent = c.r[5].w[0];
    if (!parent || guest::rd<std::uint32_t>(parent + 0x14) != kPauseMain) return false;  // FlailerScreen::ScreenHash
    if (!one_player()) {  // (split screen: the game's menu as it is)
        take_item(c);
        return false;
    }
    add_item(c);
    if (!g_item_hash) return false;
    const std::uint32_t menu = c.r[4].w[0];
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_ctor = true;
        ps2::call(c, game::FlailerMenu_ctor, 32);
        g_reentry_ctor = false;
    }
    c.r[31] = ra;
    // our item's node in front of Debug's (FlailerMenu: MenuItems head +0; FlailerMenuItem: Next +0, Prev +4, ItemHash +0xC)
    std::uint32_t ours = 0, debug = 0;
    for (std::uint32_t n = guest::rd<std::uint32_t>(menu), k = 0; n && n != menu && k < 16; n = guest::rd<std::uint32_t>(n), ++k) {
        if (guest::rd<std::uint32_t>(n + 0x0C) == g_item_hash) ours = n;
        if (g_debug_hash && guest::rd<std::uint32_t>(n + 0x0C) == g_debug_hash) debug = n;
    }
    // (in front of Exit's, as on the screen; `debug` here is just "the node ours goes in front of")
    for (std::uint32_t n = guest::rd<std::uint32_t>(menu), k = 0; g_exit_hash && n && n != menu && k < 16; n = guest::rd<std::uint32_t>(n), ++k)
        if (guest::rd<std::uint32_t>(n + 0x0C) == g_exit_hash) debug = n;
    if (ours && debug && guest::rd<std::uint32_t>(ours) != debug) {  // (not in front of it yet)
        const std::uint32_t p = guest::rd<std::uint32_t>(ours + 4), nx = guest::rd<std::uint32_t>(ours);
        ps2::st32(p, nx), ps2::st32(nx + 4, p);  // out
        const std::uint32_t before = guest::rd<std::uint32_t>(debug + 4);
        ps2::st32(ours, debug), ps2::st32(ours + 4, before);  // in, in front of Debug
        ps2::st32(before, ours), ps2::st32(debug + 4, ours);
    }
    // NFS_PHOTO_LOG=1: the menu's items in their order
    if (std::getenv("NFS_PHOTO_LOG")) {
        std::fprintf(stderr, "[photo] frame %llu: the pause menu %08X built, its items in order:", static_cast<unsigned long long>(ps2::frame_count()), menu);
        for (std::uint32_t n = guest::rd<std::uint32_t>(menu), k = 0; n && n != menu && k < 16; n = guest::rd<std::uint32_t>(n), ++k)
            std::fprintf(stderr, " %08X", guest::rd<std::uint32_t>(n + 0x0C));
        std::fprintf(stderr, " (ours %08X, Debug %08X)\n", ours, debug);
    }
    return true;
}

void pause_callback(ps2::Cpu &c) {
    if (!native::modern_mode::on() || !g_item_hash || c.r[5].w[0] != kMenuItemSelect) return;
    const std::uint32_t d = c.r[6].w[0];
    if (d && guest::rd<std::uint32_t>(d) == g_item_hash && one_player()) g_want = true;
}

// the PS button (above), every tick in menus and races
void ps_button() {
    if (native::release_build()) return;  // (cut E3, RELEASE_CUTS.md: the video's reflection switch not in the release)
    static bool held = true;  // (down at the start: not a press)
    const bool ps = ps2::host_ps_button() || scripted("ps");
    if (ps && !held && !(g_mode == Mode::photo && kViews[g_view].original)) {
        // traced -> the game's -> split -> traced
        const bool traced = native::rt_reflect_live();
        const bool on = g_split || !traced, split = !g_split && !traced;
        if (native::set_live("NFS_RT_REFLECT", on)) {
            g_split = split;
            native::set_reflect_split(split);
            const std::uint32_t look = view_look();
            ps2::set_compare_look(look != 0 || !split ? look : 3u);
            std::fprintf(stderr, "[photo] the cars' reflections %s (the PS button)\n", split ? "split: the game's | traced" : on ? "traced" : "the game's");
        } else std::fprintf(stderr, "[photo] the PS button: no ray tracing in this run\n");
    }
    held = ps;
}

void tick(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return;
    ps_button();
    if (g_releasing && !ps2::host_buttons()) g_releasing = false, ps2::set_pad_capture(false);
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    const bool in_race = player && guest::rd<std::uint32_t>(player + 4);
    const bool f3 = ps2::photo_key_take() || scripted("enter");
    {  // (NFS_PHOTO_SCRIPT freecam: as F10)
        static bool was = false;
        const bool now = scripted("freecam");
        if (now && !was) ps2::set_free_cam_mode(!ps2::free_cam_mode());
        was = now;
    }
    if (g_mode != Mode::off) {
        const bool lost = !in_race || player != free_cam::player() || !free_cam::ours(free_cam::mover_of(player));
        if (lost || (g_mode == Mode::debug && !ps2::free_cam_mode())) {
            if (lost) std::fprintf(stderr, "[photo] the race or its camera changed: the free camera off\n");
            stop(c);
        }
    }
    if (!in_race) {
        g_want = false;
        if (ps2::free_cam_mode()) ps2::set_free_cam_mode(false);
        return;
    }
    if (!tester().dir.empty()) {  // (the car tester drives photo mode itself)
        tick_tester(c, player);
        static std::uint64_t ended = 0;
        if (tester().done && !ended) ended = ps2::frame_count();
        if (ended && ps2::frame_count() > ended + 60) ps2::halt("the car tester is done");
        return;
    }
    if (g_mode == Mode::photo) {
        if ((ps2::host_buttons() | (scripted("triangle") ? kTriangle : 0)) & kTriangle & ~g_held) {
            stop(c);
            set_help("");
            return;
        }
        tick_photo(player);
        return;
    }
    if (g_mode == Mode::debug) {
        tick_debug(player);
        return;
    }
    if (free_cam::active() || ps2::edit_mode()) {  // (the track editor has the camera)
        g_want = false;
        return;
    }
    if ((g_want || f3) && one_player()) start_photo(c, player);
    else if (ps2::free_cam_mode()) start_debug(c, player);
    g_want = false;
}

}  // namespace native::photo_mode
