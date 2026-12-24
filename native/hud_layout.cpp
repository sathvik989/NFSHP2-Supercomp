// H51 (TRACK1_PLAN E2): the HUD and the menus laid out for 16:9. With --widescreen the 2D aspect factors are 3/4 of
// the game's (port/widescreen.cpp), so every aspect-corrected 2D quad keeps its shape, but x * aspect squeezes it
// towards the left edge: left elements stay right, right ones end at 3/4 of the width, centred ones sit left of centre.
// Here each UI element gets one horizontal placement for all its quads (never per quad), from where it would be on a 4:3
// screen: in the left third -> it stays at the left edge; in the right third -> moved so it keeps its distance to the
// right edge; in the middle -> moved so it stays centred; wider than 90 % of the screen (backgrounds, fades) -> not
// squeezed at all (the full width). An element is one call of FlailerRenderManager::RenderFlailerText (0x142050),
// RenderSingleFlailerBitmap (0x1426E0), RenderFlailerBitmap (0x142E68) or RenderTextIntoRectangle (0x144CC0) (the
// outermost when they nest), and always one chunk's FlailerStrip::Render (0x145740: the glyphs a text chunk queued into
// its strip are drawn there, often outside those calls: placed one by one they drifted apart, H51 first try): its quads
// are queued by our ePoly::Render (compose.cpp) and moved together at its end, before the GS reaches them. A 2D quad drawn outside any element (the rear-view mirror's picture) is placed by the same rule on
// its own, so it moves with its frame.
// In races and the front end (NFS_HUD_ANCHOR=race: races only; =0: off, the squeezed layout as before); in the front end
// the frame's elements are placed by rows (frame_end). NFS_HUD_LOG=1: each element or row once (and again when its
// placement changes): function, chunk name, x range on a 4:3 screen, placement.
// Only the rendering: the game's numbers are not touched (gameplay check same; 4:3 pictures identical).

#include "hud_layout.hpp"
#include "button_icons.hpp"
#include "christmas.hpp"
#include "port/widescreen.hpp"
#include "hud4.hpp"
#include "lan_menu.hpp"
#include "players.hpp"
#include "modern_memory.hpp"

#include "compose.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/generated.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <cstring>
#include <filesystem>
#include <set>
#include <vector>

namespace native {
bool shift_marker_x(std::uint32_t marker, float shift, float stretch, float base);  // compose.cpp
bool shift_marker_y(std::uint32_t marker, float shift);  // compose.cpp
bool scale_marker_x(std::uint32_t marker, float scale, float base, float shift);  // compose.cpp
bool extend_marker_x(std::uint32_t marker, float shift, float left, float right, float to);  // compose.cpp
bool affine_marker(std::uint32_t marker, float ax, float bx, float ay, float by);  // compose.cpp
void hold_marker(std::uint32_t marker, bool hold);  // compose.cpp
}

namespace native::hud_layout {

namespace {

constexpr float kAspect2d = 0.8f;  // NTSC / PAL AspectRatio2dx in the executable (port/widescreen.cpp)

enum Place { kLeft, kCentre, kRight, kFull };
const char *const kPlaceNames[] = {"left", "centre", "right", "full width"};

bool log_on() {
    static const bool on = [] { const char *v = std::getenv("NFS_HUD_LOG"); return v && *v == '1'; }();
    return on;
}

struct Element {
    const char *function = nullptr;
    std::string name;
    std::vector<std::uint32_t> markers;
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, aspect = 1.0f;
    int width = 640;
    std::uint32_t chunk = 0;  // its flailer object (H109: whose HUD)
};
// the front end's finished elements of this frame, placed by rows at its end (frame_end)
thread_local std::vector<Element> g_frame;
std::map<std::string, unsigned> g_lost;  // NFS_HUD_LOG: elements the GS drew before their row was placed
// the elements open now: FlailerStrip::Render (one chunk's text / bitmap, its chain of strips) always opens its own (the
// render manager may draw many chunks' strips from inside one of the other calls); the other calls open one only when
// none is open. Quads go to the innermost.
struct Open {
    Element element;
    bool strip = false;
};
thread_local std::vector<Open> g_open;
thread_local bool g_reentry = false;  // our own ps2::call of the hooked function: let the game's code run
thread_local bool g_blueprint_seen = false;  // (the LAN lobby) a *_BP_OBJECT element ended this frame, whatever its place

// the placement for a range [x0, x1) of squeezed screen x (x * aspect) on a screen `width` wide; the squeeze f
Place place(float x0, float x1, float f, int width) {
    const float w = static_cast<float>(width);
    // full width: a background from the screen's left edge (not a popup's bars nearly across it while sliding in: they
    // were stretched from the left edge, the help popup jumping at the end of its slide)
    if (x1 - x0 >= 0.9f * f * w && x0 / f <= 32.0f) return kFull;  // (car select's CAR_LOGO starts at 23, the help's bars at 48)
    const float centre = (x0 + x1) * 0.5f / f;  // where it would be on a 4:3 screen
    return centre < w / 3.0f ? kLeft : centre > 2.0f * w / 3.0f ? kRight : kCentre;
}

float shift_for(Place p, float f, int width) {
    const float w = static_cast<float>(width);
    return p == kCentre ? std::round((1.0f - f) * 0.5f * w) : p == kRight ? std::round((1.0f - f) * w) : 0.0f;
}

void note(const char *function, const std::string &name, float x0, float x1, float f, Place p) {
    if (!log_on()) return;
    static std::map<std::string, Place> seen;
    const std::string key = std::string(function) + ":" + name;
    const auto it = seen.find(key);
    if (it != seen.end() && it->second == p) return;
    seen[key] = p;
    std::fprintf(stderr, "[hud] frame %llu %s \"%s\": x %.0f..%.0f on a 4:3 screen -> %s\n", static_cast<unsigned long long>(ps2::frame_count()), function,
                 name.c_str(), static_cast<double>(x0 / f), static_cast<double>(x1 / f), kPlaceNames[p]);
}

bool rows_on();

bool log_on();
bool front_end() { return guest::rd<std::uint32_t>(native::players::by_number()) == 0; }  // no player (Player::pPlayersByNumber[0])
// the pause menu in a race (PauseMenu *pPauseMenu 0x3276FC, State +0: ePAUSE_NOT_PAUSED = 0): laid out by rows like the
// front end's menus (one by one its panel's bars and texts came apart and ran off the right)
bool paused() {
    const std::uint32_t menu = guest::rd<std::uint32_t>(game::pPauseMenu);
    return menu && guest::rd<std::uint32_t>(menu) != 0;
}
// a menu screen of the game's menu system up in a race (the starting grid, race over, ...: FlailerScreenList
// *CurrentMenuSystem 0x32760C, CurrentScreen +0x19C); NFS_HUD_LOG prints it when it changes
bool menu_screen() {
    const std::uint32_t menus = guest::rd<std::uint32_t>(game::CurrentMenuSystem);
    const std::uint32_t screen = menus ? guest::rd<std::uint32_t>(menus + 0x19Cu) : 0;
    static std::uint32_t told = 1;
    if (log_on() && screen != told) {
        told = screen;
        std::string name;  // FlailerScreenNode Config +0x10 -> FlailerScreenConfig ScreenName +0x08
        const std::uint32_t config = screen ? guest::rd<std::uint32_t>(screen + 0x10u) : 0, text = config ? guest::rd<std::uint32_t>(config + 0x08u) : 0;
        for (std::uint32_t i = 0; text && i < 40; ++i) {
            const char ch = static_cast<char>(guest::rd<std::uint8_t>(text + i));
            if (!ch) break;
            name += ch;
        }
        std::fprintf(stderr, "[hud] frame %llu: menu screen %08X %s\n", static_cast<unsigned long long>(ps2::frame_count()), screen, name.c_str());
    }
    return screen != 0;
}
bool by_rows() { return front_end() || paused() || menu_screen(); }  // menus in a race: the starting grid, race over, pause

thread_local int g_tree = 0;  // (H103) inside the championship tree's drawing: tree_begin / tree_end
// (H104) the strips queued inside the tree's / S1's drawing (FlailerObjectChunk::pFlailerStrip +0x2C after the render call)
// -> their tags, until FlailerStrip::Render draws them
constexpr unsigned kTagTree = 1, kTagS1 = 2, kTagYellow = 4;
thread_local int g_s1 = 0, g_strip_s1 = 0, g_y = 0, g_strip_y = 0;
thread_local std::map<std::uint32_t, unsigned> g_strip_tags;
unsigned current_tag() { return (g_tree && ps2::g_options.widescreen ? kTagTree : 0u) | (g_s1 ? kTagS1 : 0u) | (g_y ? kTagYellow : 0u); }

// (H109) the 4-way car select: a player's element (its car select screen or popup, laid out for a full-width half) into its
// quarter, the whole half's layout at half size (centred in the quarter's height): a full-width element across the
// quarter, any other one at half size about its place in the half's 4:3 proportions (16:9: each keeps its shape);
// player 3 of 3 (the whole bottom half): false, left to end_element's own placing (16:9 rows, hud4::shift moves it down)
// (H109) the quarter's placing of a part of a player's screen: x -> ax x + cx, y -> 0.5 y + cy; a part not full width at
// half size about the place of `centre` (its row's middle) in the half's 4:3 proportions
struct Fitted {
    Element e;
    int who;
    float f;
};
thread_local std::vector<Fitted> g_fitted;  // this frame's, placed by rows at its end (frame_end)

void fit_marker(const Element &e, float f, int who, bool full, float centre) {
    int column = 0, row = 0, source = 0, height = 0;
    hud4::quarter(who, &column, &row, &source, &height);
    const float w = static_cast<float>(e.width), h = static_cast<float>(height);
    const float bx = 2048.0f - static_cast<float>(e.width >> 1), by = 2048.0f - static_cast<float>(height >> 1);
    const float squeeze = f < 0.999f ? f : 1.0f;
    // (the lead, 2026-11-18) the half's "stage" (the car's floor: the swap's CAR_FADE_OVERLAY, GRID, BLACKMASK) at the
    // quarter's bottom, as views4.cpp moves the 3D picture (the light on the bottom edge); the rest centred in its height
    const bool stage = e.name == "CAR_FADE_OVERLAY" || e.name == "GRID" || e.name == "BLACKMASK";
    const float qx = bx + static_cast<float>(column) * w * 0.5f, qy = by + static_cast<float>(row) * h * 0.5f + h * (stage ? 0.25f : 0.125f);
    const float sy = by + static_cast<float>(source) * h * 0.5f;
    // the bottom screen's GRID / BLACKMASK as the top screen's (the lead: its grid "not faded"): its grid is in the half's
    // middle (1/4..3/4 of its height) below its mask (0..1/4), clear of it; the top screen's fills the half under a mask on
    // its upper half (the game's two layouts, NFS_HUD4_LOG=2): y about the half's top stretched by 2 (the grid from 1/4), its
    // quads drawn with the top screen's texture rows and fade (bottom_grid, compose.cpp)
    float k = 1.0f, o = 0.0f;
    if (source == 1 && (e.name == "GRID" || e.name == "BLACKMASK")) k = 2.0f, o = e.name == "GRID" ? h * 0.125f : 0.0f;
    float ax = 0.5f, cx = 0.0f;
    if (full) ax = 0.5f / squeeze, cx = qx - bx * ax;
    else cx = qx + centre / squeeze * 0.5f - (bx + centre) * 0.5f;
    for (const std::uint32_t m : e.markers) affine_marker(m, ax, cx, 0.5f * k, qy - 0.5f * k * (sy + o));
}

// (H109) the 4-way car select: a player's element (its car select screen or popup, laid out for a full-width half) into its
// quarter, the whole half's layout at half size (centred in the quarter's height): a full-width element across the
// quarter now; any other one at the frame's end, its row (as frame_end's: the thumbnail strip's tiles, the stats' words)
// at half size about the row's place in the half's 4:3 proportions (16:9: each keeps its shape; by each tile's own place
// the strip's tiles came apart, the lead's R1); player 3 of 3 (the whole bottom half): false, left to end_element's own
// placing (16:9 rows, hud4::shift moves it down)
bool fit_element(Element &e, float f, int who) {
    int column = 0, row = 0, source = 0, height = 0;
    hud4::quarter(who, &column, &row, &source, &height);
    const float w = static_cast<float>(e.width), h = static_cast<float>(height);
    const float by = 2048.0f - static_cast<float>(height >> 1);
    const float squeeze = f < 0.999f ? f : 1.0f;
    // an element the game parks off the screen (CLASS below it, a menu item right of it: clipped in 2 players) stays unseen
    // (fitted at half size it would land inside): all its corners onto one point
    if (e.y0 >= by + h || e.y1 <= by || e.x0 >= w * squeeze + 1.0f || e.x1 <= -1.0f) {
        for (const std::uint32_t m : e.markers) affine_marker(m, 0.0f, 0.0f, 0.0f, 0.0f);
        return true;
    }
    if (column < 0) return false;  // (the whole bottom row: placed as the race's player 3 of 3, rows kept together)
    if (place(e.x0, e.x1, f, e.width) == kFull) fit_marker(e, f, who, true, 0.0f);
    else g_fitted.push_back({e, who, f});
    return true;
}

// frame_end: the deferred ones by rows (frame_end's rule: overlapping in height by half the lower, at most the taller's
// height apart across), per player
void fit_rows() {
    const std::size_t n = g_fitted.size();
    if (n == 0) return;
    std::vector<std::size_t> root(n);
    for (std::size_t i = 0; i < n; ++i) root[i] = i;
    const auto find = [&](std::size_t i) {
        while (root[i] != i) i = root[i] = root[root[i]];
        return i;
    };
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = i + 1; j < n; ++j) {
            const Element &a = g_fitted[i].e, &b = g_fitted[j].e;
            // (a popup's rows not with the screen's under it: the screen moved while it was open, the lead's R1s; a popup is
            // one block: its rows' own centres moved its pieces apart while its highlight pulsed)
            if (g_fitted[i].who != g_fitted[j].who || hud4::popup_object(a.chunk) != hud4::popup_object(b.chunk)) continue;
            if (hud4::popup_object(a.chunk)) {
                root[find(i)] = find(j);
                continue;
            }
            const float ha = a.y1 - a.y0, hb = b.y1 - b.y0, f = g_fitted[i].f;
            const float overlap = std::min(a.y1, b.y1) - std::max(a.y0, b.y0);
            const float gap = (std::max(a.x0, b.x0) - std::min(a.x1, b.x1)) / f;
            if (overlap > 0.5f * std::min(ha, hb) && gap <= std::max(ha, hb)) root[find(i)] = find(j);
        }
    std::map<std::size_t, std::pair<float, float>> span;
    for (std::size_t i = 0; i < n; ++i) {
        auto [it, fresh] = span.try_emplace(find(i), g_fitted[i].e.x0, g_fitted[i].e.x1);
        if (!fresh) it->second.first = std::min(it->second.first, g_fitted[i].e.x0), it->second.second = std::max(it->second.second, g_fitted[i].e.x1);
    }
    // a player's popup keeps the centre it opened with (the lead's R1s: it crept ~1 cm while its highlight pulsed)
    static float popup_centre[4];
    static bool popup_open[4];
    bool popup_now[4] = {};
    for (std::size_t i = 0; i < n; ++i) {
        const auto &sp = span[find(i)];
        float centre = (sp.first + sp.second) * 0.5f;
        const int who = g_fitted[i].who;
        if (who >= 0 && who < 4 && hud4::popup_object(g_fitted[i].e.chunk)) {
            if (!popup_open[who] && !popup_now[who]) popup_centre[who] = centre;
            popup_now[who] = true;
            centre = popup_centre[who];
        }
        fit_marker(g_fitted[i].e, g_fitted[i].f, who, false, centre);
    }
    for (int k = 0; k < 4; ++k) popup_open[k] = popup_now[k];
    g_fitted.clear();
}

// (the lead, 2026-12-18) places 10 .. 16, which the game's HUD has no room for (Modern's 16 racers). The big one (BIGRACE_POSITION, its right
// edge fixed, so the first digit ran off the screen's left edge) starts at the live split list's left edge (x 22 of 640), its "th", "/16" and
// the flying copy (BIGRACE_POSITION_2) moved along with it; a list's two digits are centred on its swatch, as one digit is. One digit: untouched.
// The HUD's text objects stay as the game has them: only their quads of this frame move
void two_digit_places(Element &e, float f) {
    if (e.markers.empty() || !e.chunk || !native::modern_memory::limits_on()) return;
    const bool big = e.name.compare(0, 8, "BIGRACE_") == 0, list = e.name.compare(0, 14, "LIVE_SPLIT_POS") == 0 && e.name.size() == 15;
    if (!big && !list) return;
    const auto digit = [&](std::uint32_t k) { const char ch = guest::rd<char>(e.chunk + 0x64u + k); return ch >= '0' && ch <= '9'; };
    const bool two = digit(0) && digit(1);
    const float unit = static_cast<float>(e.width) / 640.0f * f;  // one of the HUD's 640 across, as drawn
    float dx = 0.0f;
    if (list) {
        if (two) dx = -3.0f * unit;
    } else {
        // (2026-12-22, the lead's 4-player "15th": the "th" on the 5) The game draws a HUD's "th" (BIGRACE_EXTENSION) and "/16"
        // (BIGRACE_TOTAL) before its number, so they took the move the number had the frame before: on the first frame of a
        // two-digit place (the HUD's first, or 9th -> 10th) the number moved and they did not. Each part's markers of this
        // frame are kept; when the number finds its move, the parts already drawn get the difference.
        struct Part { std::uint32_t chunk, marker; float units; std::uint64_t frame; };
        struct Big { std::uint32_t chunk; float units; };
        static std::vector<Big> seen;     // each HUD's big place and its move; its other parts lie right behind it in the HUD's data
        static std::vector<Part> parts;   // the parts drawn this frame, and the move they got
        const std::uint64_t now = ps2::frame_count();
        std::erase_if(parts, [&](const Part &p) { return p.frame + 1 < now; });
        auto it = std::find_if(seen.begin(), seen.end(), [&](const Big &b) { return e.chunk >= b.chunk && e.chunk - b.chunk < 0x400u; });
        if (e.name == "BIGRACE_POSITION") {
            if (it == seen.end() || it->chunk != e.chunk) {
                if (seen.size() >= 8) seen.clear();
                seen.push_back({e.chunk, 0.0f}), it = seen.end() - 1;
            }
            const float scale = guest::rd<float>(e.chunk + 0x38u);
            it->units = two ? std::max(0.0f, 22.0f * scale - e.x0 / unit) : 0.0f;
            static bool told = false;
            if (two && !told && log_on()) told = true, std::fprintf(stderr, "[hud] a two-digit place: drawn from %.1f of 640, moved %.1f\n", static_cast<double>(e.x0 / unit), static_cast<double>(it->units));
            const float base = 2048.0f - static_cast<float>(e.width >> 1);
            for (Part &p : parts)
                if (p.frame == now && p.chunk > e.chunk && p.chunk - e.chunk < 0x400u && p.units != it->units) {
                    shift_marker_x(p.marker, (it->units - p.units) * unit, 1.0f, base);
                    p.units = it->units;
                }
        }
        if (it != seen.end()) dx = it->units * unit;
        if (e.name != "BIGRACE_POSITION")
            for (const std::uint32_t m : e.markers) parts.push_back({e.chunk, m, it != seen.end() ? it->units : 0.0f, now});
    }
    if (dx == 0.0f) return;
    const float base = 2048.0f - static_cast<float>(e.width >> 1);
    for (const std::uint32_t m : e.markers) shift_marker_x(m, dx, 1.0f, base);
    e.x0 += dx, e.x1 += dx;
}

void end_element(Element &e) {
    const float f = e.aspect / kAspect2d;
    two_digit_places(e, f);
    if (!e.markers.empty() && hud4::fitting()) {
        if (const int who = hud4::player_of(e.chunk); who >= 0) {
            static const bool fit_log = [] { const char *v = std::getenv("NFS_HUD4_LOG"); return v && *v == '2'; }();
            static std::set<std::string> fit_told;
            if (fit_log && fit_told.insert(std::to_string(who) + e.function + ":" + e.name).second)
                std::fprintf(stderr, "[hud4] car select: player %d element %s \"%s\" x %.0f..%.0f y %.0f..%.0f %s\n", who + 1, e.function, e.name.c_str(),
                             static_cast<double>(e.x0), static_cast<double>(e.x1), static_cast<double>(e.y0), static_cast<double>(e.y1),
                             kPlaceNames[place(e.x0, e.x1, f, e.width)]);
            if (fit_element(e, f, who)) return;
        }
        static const bool log = [] { const char *v = std::getenv("NFS_HUD4_LOG"); return v && *v == '1'; }();
        static std::set<std::string> told;
        if (log && hud4::player_of(e.chunk) < 0 && told.insert(std::string(e.function) + ":" + e.name).second)
            std::fprintf(stderr, "[hud4] car select: element %s \"%s\" chunk %08X (no player's) x %.0f..%.0f y %.0f..%.0f\n", e.function, e.name.c_str(), e.chunk,
                         static_cast<double>(e.x0), static_cast<double>(e.x1), static_cast<double>(e.y0), static_cast<double>(e.y1));
    }
    // (H109) 3-4 players: a player's HUD element into its view (hud4.cpp): after the 16:9 placement (a full-width one,
    // un-squeezed by it, then scaled to its view's width), or before a menu row's (placed at the frame's end)
    const int who = e.markers.empty() ? -1 : hud4::player_of(e.chunk);
    const auto into_view = [&] {
        // (an element its screen places wholly off the screen stays there: player 2's TACHGRADIENT, below the 2-player
        // screen, moved up a half came into player 4's quarter)
        if (who < 0 || hud4::off_screen(e.y0, e.y1)) return;
        float dx = 0.0f, dy = 0.0f, sx = 1.0f;
        if (!hud4::own_view(who, e.y0, e.y1, &dy)) hud4::shift(who, place(e.x0, e.x1, f, e.width), e.width, &dx, &dy, &sx);
        static const bool ww_log = [] { const char *v = std::getenv("NFS_HUD4_WW"); return v && *v == '1'; }();
        if (ww_log && e.name.find("WRONG") != std::string::npos && ps2::frame_count() % 10 == 0)
            std::fprintf(stderr, "[hud4-ww] frame %llu draw player %d %s x %.1f..%.1f y %.1f..%.1f place %d dx %.1f dy %.1f\n",
                         static_cast<unsigned long long>(ps2::frame_count()), who + 1, e.name.c_str(), static_cast<double>(e.x0), static_cast<double>(e.x1),
                         static_cast<double>(e.y0), static_cast<double>(e.y1), static_cast<int>(place(e.x0, e.x1, f, e.width)), static_cast<double>(dx), static_cast<double>(dy));
        const float base = 2048.0f - static_cast<float>(e.width >> 1);
        for (const std::uint32_t m : e.markers) {
            if (sx != 1.0f) scale_marker_x(m, sx, base, dx);
            else if (dx != 0.0f) shift_marker_x(m, dx, 1.0f, base);
            if (dy != 0.0f) shift_marker_y(m, dy);
        }
    };
    // (2026-12-22) 3-4 players: the music title box (its own screen, laid out for the whole screen, bottom left - with two players over player 2's half) at half
    // size towards the screen's bottom left corner: into the bottom left view (player 3's) the way the track maps go into theirs, over a quarter of it, not half
    if (!e.markers.empty() && hud4::on() && (e.name.rfind("CHYRON_BG_", 0) == 0 || e.name == "SONG_TITLE" || e.name == "ARTIST_NAME" || e.name.rfind("RECORD_TITLE", 0) == 0)) {
        int column = 0, row = 0, source = 0, height = 0;
        hud4::quarter(2, &column, &row, &source, &height);
        const float left = 2048.0f - static_cast<float>(e.width >> 1), bottom = 2048.0f + static_cast<float>(height >> 1);
        for (const std::uint32_t m : e.markers) affine_marker(m, 0.5f, left * 0.5f, 0.5f, bottom * 0.5f);
    }
    // (H103, the lead: at 16:9 the tree's off-centre events stretched, their numbers off their boxes) a piece of the
    // championship tree: every piece the same centre shift, the tree kept as the 4:3 picture centred on the screen
    if (g_tree && !e.markers.empty() && f < 0.999f) {
        note(e.function, e.name, e.x0, e.x1, f, kCentre);
        if (on())
            for (const std::uint32_t m : e.markers) shift_marker_x(m, shift_for(kCentre, f, e.width), 1.0f, 2048.0f - static_cast<float>(e.width >> 1));
        return;
    }
    // (the LAN lobby, 2026-12-23, the lead's F9: "the window had stretched itself to the right edge") frame_end knows a blueprint screen
    // by a *_BP_OBJECT among the frame's elements; the drifting wireframe (FADING_BP_OBJECT) is at times full width, placed below at
    // once and never among them - the screen's pieces at the 4:3 edge were then lengthened to the wide one. Seen here, whatever its place
    if (e.name.find("_BP_OBJECT") != std::string::npos && native::lan_menu::lobby_open()) g_blueprint_seen = true;
    // placed with its row at the frame's end; a full-width element (a background) joins no row, so it is placed now: the
    // GS may draw it before the frame's end (the menus' grid and panels stayed squeezed into the left 3/4 otherwise)
    if (!e.markers.empty() && f < 0.999f && on() && by_rows() && rows_on() && place(e.x0, e.x1, f, e.width) != kFull) {
        into_view();
        g_frame.push_back(std::move(e));
        return;
    }
    if (!e.markers.empty() && f < 0.999f) {
        const Place p = place(e.x0, e.x1, f, e.width);
        note(e.function, e.name, e.x0, e.x1, f, p);
        if (on())
            for (const std::uint32_t m : e.markers)
                shift_marker_x(m, shift_for(p, f, e.width), p == kFull ? f : 1.0f, 2048.0f - static_cast<float>(e.width >> 1));
    }
    into_view();
}

// H51 (the lead: menu texts and the car select's logo strip came apart, piece by piece): in the front end a text line or a
// row of logos is many elements, each placed on its own (left / centre / right by its own middle) so their gaps
// changed. Here the frame's elements are joined into rows first: two elements are one row when their heights overlap
// by more than half the smaller one and the gap between them (on a 4:3 screen) is at most the taller one's height;
// each row then gets one placement from its whole x range, so its pieces keep their 4:3 spacing. Full-width
// elements (backgrounds) stay on their own. NFS_HUD_ROWS=0: each element on its own, as before.
bool rows_on() {
    static const bool on = [] { const char *v = std::getenv("NFS_HUD_ROWS"); return !(v && *v == '0'); }();
    return on;
}

// (M-91) set_object_pictures: object name -> file, and the loaded pictures (render side: replace_poly_render, EE thread)
std::mutex g_pictures_lock;
std::map<std::string, ObjectPicture> g_pictures;
bool g_follow_names = false;
std::chrono::steady_clock::time_point g_pictures_when{};
std::map<std::uint32_t, ObjectPicture> g_texture_pictures;  // (H116) by the texture a bitmap object asks for (under the lock)
std::map<std::uint32_t, std::uint32_t> g_texture_stand_ins;   // (H116) that texture -> the real texture whose TextureInfo it uses
std::atomic<bool> g_any_texture_pictures{false};

// (H116) a bitmap object asking for a texture with a picture of ours (a texture the pack lacks): before the game builds its
// strip (the render calls below, before the game's code), its cached TextureInfo (FlailerBitmapChunk::pTextureInfo +0x54,
// which every lookup reads first: FlailerBitmapChunk::GetTextureInfo, RenderFlailerBitmap, ...) is the stand-in's, so it
// has the stand-in's size and S / T (else GetTextureInfo(hash, 1)'s small default); its TextureHash (+0x50) stays ours,
// which object_picture finds
void stand_in(ps2::Cpu &c, std::uint32_t chunk) {
    if (!g_any_texture_pictures || !chunk || guest::rd<std::uint8_t>(chunk + 0x28u) != 2u) return;
    std::uint32_t real = 0;
    {
        std::lock_guard<std::mutex> hold(g_pictures_lock);
        const auto at = g_texture_stand_ins.find(guest::rd<std::uint32_t>(chunk + 0x50u));
        if (at == g_texture_stand_ins.end()) return;
        real = at->second;
    }
    const ps2::Cpu saved = c;
    {
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(real);
        c.r[5].sd[0] = 1;
        c.r[6].sd[0] = 0;
        ps2::call(c, game::GetTextureInfo, 32);  // GetTextureInfo(hash, return_default, include_unloaded)
    }
    const std::uint32_t info = c.r[2].w[0];
    c = saved;
    if (info && guest::rd<std::uint32_t>(chunk + 0x54u) != info) ps2::st32(chunk + 0x54u, info);
}

// set again in the last 0.2 s (the car select sets them every frame; gone with it)
bool pictures_on() {
    if (!g_follow_names) return false;
    std::lock_guard<std::mutex> hold(g_pictures_lock);
    if (std::chrono::steady_clock::now() - g_pictures_when < std::chrono::milliseconds(200)) return true;
    g_follow_names = false;
    g_pictures.clear();
    return false;
}

// one UI element: its whole call, the quads it queues placed together at its end
bool element_impl(ps2::Cpu &c, std::uint32_t pc, const char *function, std::uint32_t chunk, bool strip);
// (H104) a queued strip's tag (FlailerStrip::Render: `strip` its address) or the tag a render call's queued strip gets
bool element(ps2::Cpu &c, std::uint32_t pc, const char *function, std::uint32_t chunk, bool strip, std::uint32_t strip_at = 0) {
    if (!strip) stand_in(c, chunk);
    if (g_reentry) {
        g_reentry = false;
        return false;
    }
    unsigned tag = 0;
    if (strip && !g_strip_tags.empty()) {
        const auto it = g_strip_tags.find(strip_at);
        if (it != g_strip_tags.end()) tag = it->second, g_strip_tags.erase(it);
    }
    const unsigned queue_tag = strip ? 0u : current_tag();
    if (!tag && !queue_tag) return element_impl(c, pc, function, chunk, strip);
    if (tag & kTagTree) ++g_tree;
    if (tag & kTagS1) ++g_strip_s1;
    if (tag & kTagYellow) ++g_strip_y;
    bool done = element_impl(c, pc, function, chunk, strip);
    if (!done) {  // (no layout now: the game's call still runs here, for its strip's tag)
        const ps2::Reg128 ra = c.r[31];
        {
            ps2::NoUnwind hold;
            g_reentry = true;
            ps2::call(c, pc, 32);
            g_reentry = false;
        }
        c.r[31] = ra;
        done = true;
    }
    if (tag & kTagTree) --g_tree;
    if (tag & kTagS1) --g_strip_s1;
    if (tag & kTagYellow) --g_strip_y;
    if (queue_tag && chunk) {
        if (g_strip_tags.size() > 4096) g_strip_tags.clear();  // (never drawn: not to grow)
        if (const std::uint32_t s = guest::rd<std::uint32_t>(chunk + 0x2Cu)) g_strip_tags[s] |= queue_tag;
    }
    return done;
}

bool element_impl(ps2::Cpu &c, std::uint32_t pc, const char *function, std::uint32_t chunk, bool strip) {
    if (!ps2::g_options.widescreen && !pictures_on() && !hud4::placing() && !g_any_texture_pictures) return false;
    const bool opens = strip ? g_open.empty() || !g_open.back().strip : g_open.empty();
    if (opens) {
        Open o;
        o.strip = strip;
        o.element.function = function;
        o.element.chunk = chunk;
        for (std::uint32_t i = 0; chunk && i < 24; ++i) {  // FlailerObjectChunk::Name (+0x10)
            const char ch = guest::rd<char>(chunk + 0x10 + i);
            if (!ch) break;
            o.element.name += ch;
        }
        g_open.push_back(std::move(o));
    }
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry = true;
        ps2::call(c, pc, 32);
        g_reentry = false;
    }
    c.r[31] = ra;
    if (opens) {
        end_element(g_open.back().element);
        // (the lead 2026-12-10: the speedometer jumped) its quads placed: the render thread may take them now
        for (const std::uint32_t m : g_open.back().element.markers) native::hold_marker(m, false);
        g_open.pop_back();
    }
    return true;
}

bool render_text(ps2::Cpu &c) {
    // (the Controller configuration screens' Help hint: its own glyph for this draw, button_icons.cpp)
    if (g_reentry) return element(c, game::FlailerRenderManager_RenderFlailerText, "RenderFlailerText", c.r[5].w[0], false);  // (our own call: the game's)
    native::christmas::text_drawn(c.r[5].w[0]);  // (25 December: the memory card screen's line under "loaded", christmas.cpp)
    const native::button_icons::HelpSwap help = native::button_icons::help_glyph(c.r[5].w[0]);
    if (!help.any()) return element(c, game::FlailerRenderManager_RenderFlailerText, "RenderFlailerText", c.r[5].w[0], false);
    if (!element(c, game::FlailerRenderManager_RenderFlailerText, "RenderFlailerText", c.r[5].w[0], false)) {
        const ps2::Reg128 ra = c.r[31];
        {
            ps2::NoUnwind hold;
            g_reentry = true;
            ps2::call(c, game::FlailerRenderManager_RenderFlailerText, 32);
            g_reentry = false;
        }
        c.r[31] = ra;
    }
    native::button_icons::help_glyph_end(help);
    return true;
}
bool render_single_bitmap(ps2::Cpu &c) { return element(c, game::FlailerRenderManager_RenderSingleFlailerBitmap, "RenderSingleFlailerBitmap", c.r[5].w[0], false); }
bool render_bitmap(ps2::Cpu &c) { return element(c, game::FlailerRenderManager_RenderFlailerBitmap, "RenderFlailerBitmap", c.r[5].w[0], false); }
bool render_text_rect(ps2::Cpu &c) { return element(c, game::FlailerRenderManager_RenderTextIntoRectangle, "RenderTextIntoRectangle", c.r[6].w[0], false); }
// FlailerStrip::Render(FlailerStrip*, eView*): one chunk's polys (FlailerStrip::pParentObj +8), its chained strips with it
// (H103) the tree's connection bars and its cursor indicator: drawn as part of the tree (their own code runs inside)
bool tree_part(ps2::Cpu &c, std::uint32_t fn) {
    thread_local bool reentry = false;
    if (reentry || !ps2::g_options.widescreen) return false;
    const ps2::Reg128 ra = c.r[31];
    tree_begin();
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, fn, 32);
        reentry = false;
    }
    tree_end();
    c.r[31] = ra;
    return true;
}
bool render_connection_bar(ps2::Cpu &c) { return tree_part(c, game::tEventGroup_RenderConnectionBar); }
bool render_indicator(ps2::Cpu &c) { return tree_part(c, game::tEventTreeView_RenderIndicator); }

bool render_strip(ps2::Cpu &c) {
    return element(c, game::FlailerStrip_Render, "FlailerStrip::Render", guest::rd<std::uint32_t>(c.r[4].w[0] + 8), true, c.r[4].w[0]);
}

}  // namespace

bool on() {
    // races only (the lead: the in-race HUD is right at 16:9; the front end's menus / car select keep the game's squeezed
    // layout for now): a player exists only in a race (Player::pPlayersByNumber[0]). NFS_HUD_ANCHOR=0 off; =all also in
    // the front end
    // (since the rows below: the front end too by default; NFS_HUD_ANCHOR=race the races only, as before)
    static const int mode = [] { const char *v = std::getenv("NFS_HUD_ANCHOR"); return v && *v == '0' ? 0 : v && std::string(v) == "race" ? 1 : 2; }();
    if (!mode || !ps2::g_options.widescreen) return false;
    return mode == 2 || guest::rd<std::uint32_t>(native::players::by_number()) != 0;
}

bool in_element() { return !g_open.empty(); }

// (H104, the lead: the tree clipped short of the wide window's right edge) while the tree draws at 16:9, the game's clip
// window (vFlailerTextClipMax.x: MaybeClipPoly drops the polys past it, in the 640-wide 4:3 units) reaches as far as its
// window does: the window's bars are lengthened to the wide screen's edge, the tree's pieces only centred, so a piece at
// x lands there at x = edge + (1 - f) x 640 / (2 f) (f = 0.75: + 107)
thread_local float g_clip_kept = 0.0f;
void clip_wide(bool on) {
    if (!ps2::g_options.widescreen) return;
    const std::uint32_t at = game::vFlailerTextClipMax;
    if (on) {
        g_clip_kept = guest::rd<float>(at);
        const float f = native::port::wide_factor(), extra = (1.0f - f) * 640.0f / (2.0f * f);  // (0.75 at 16:9)
        if (g_clip_kept >= 600.0f) { const float v = g_clip_kept + extra; std::uint32_t w; std::memcpy(&w, &v, 4); ps2::st32(at, w); }  // (only a window to the 4:3 right edge)
    } else {
        std::uint32_t w;
        std::memcpy(&w, &g_clip_kept, 4);
        ps2::st32(at, w);
    }
}
void tree_begin() {
    if (!g_tree++) clip_wide(true);
}
void tree_end() {
    if (g_tree && !--g_tree) clip_wide(false);
}
void s1_begin(bool yellow) { ++(yellow ? g_y : g_s1); }
void s1_end(bool yellow) { int &n = yellow ? g_y : g_s1; if (n) --n; }
bool strip_s1() { return g_strip_s1 > 0; }
bool strip_yellow() { return g_strip_y > 0; }

struct PlayerPictures {
    std::map<std::string, ObjectPicture> pictures;
    std::chrono::steady_clock::time_point when{};
    std::map<std::string, ObjectPicture> objects;  // (H109) its carousel's badges (set_player_object_pictures, each frame)
    std::chrono::steady_clock::time_point objects_when{};
};
PlayerPictures g_player_pictures[4];  // (under g_pictures_lock)

void set_player_picture(int player, const std::string &key, ObjectPicture picture) {
    if (player < 0 || player >= 4) return;
    std::lock_guard<std::mutex> hold(g_pictures_lock);
    PlayerPictures &p = g_player_pictures[player];
    if (picture.file.empty()) p.pictures.erase(key);
    else p.pictures[key] = std::move(picture);
    p.when = std::chrono::steady_clock::now();
}

void set_player_object_pictures(int player, std::map<std::string, ObjectPicture> pictures) {
    if (player < 0 || player >= 4) return;
    std::lock_guard<std::mutex> hold(g_pictures_lock);
    g_player_pictures[player].objects = std::move(pictures);
    g_player_pictures[player].objects_when = std::chrono::steady_clock::now();
}

void set_texture_picture(std::uint32_t texture_hash, ObjectPicture picture, std::uint32_t stand_in_hash) {
    std::lock_guard<std::mutex> hold(g_pictures_lock);
    if (picture.file.empty() && !picture.fill[0]) g_texture_pictures.erase(texture_hash), g_texture_stand_ins.erase(texture_hash);
    else g_texture_pictures[texture_hash] = std::move(picture), g_texture_stand_ins[texture_hash] = stand_in_hash;
    g_any_texture_pictures = !g_texture_pictures.empty();
}

void set_object_pictures(std::map<std::string, ObjectPicture> pictures) {
    std::lock_guard<std::mutex> hold(g_pictures_lock);
    g_follow_names = !pictures.empty();
    g_pictures = std::move(pictures);
    g_pictures_when = std::chrono::steady_clock::now();
}

// a flat colour swatch (ObjectPicture::fill), made once a colour pair: 16 x 16 as the disc's COLORSWATCH_*, whose striped ones have the first
// colour where x + y < 15
TextureRef flat_swatch(std::uint32_t first, std::uint32_t second) {
    static std::map<std::pair<std::uint32_t, std::uint32_t>, TextureRef> made;
    TextureRef &t = made[{first, second}];
    if (t) return t;
    constexpr int kSide = 16;
    auto p = std::make_shared<PreparedTexture>();
    p->image.width = p->image.height = kSide;
    p->image.rgba.resize(kSide * kSide * 4);
    for (int y = 0; y < kSide; ++y)
        for (int x = 0; x < kSide; ++x) {
            const std::uint32_t rgb = x + y < kSide - 1 ? first : second;
            std::uint8_t *q = &p->image.rgba[static_cast<std::size_t>(y * kSide + x) * 4];
            q[0] = static_cast<std::uint8_t>(rgb >> 16), q[1] = static_cast<std::uint8_t>(rgb >> 8), q[2] = static_cast<std::uint8_t>(rgb), q[3] = 255;
        }
    p->alpha = 0x44, p->fix = 0;
    p->alpha_test = true, p->linear = true, p->clamp_s = p->clamp_t = true, p->ok = true;
    return t = std::move(p);
}

TextureRef object_picture(const char *name, bool *grow, bool *left, bool *fill) {
    if (!name || !*name) return nullptr;
    ObjectPicture want;
    {
        // (H92) by the name, or by its hash, "#XXXXXXXX" (bStringHash: an object known only by its hash, the car logo 0xB270D4A5)
        std::uint32_t h = 0xFFFFFFFFu;
        for (const char *k = name; *k; ++k) h = h * 33u + static_cast<std::uint8_t>(*k);
        char key[12];
        std::snprintf(key, sizeof key, "#%08X", h);
        auto in = [&](const std::map<std::string, ObjectPicture> &m) {
            auto at = m.find(name);
            if (at == m.end()) at = m.find(key);
            if (at == m.end()) return false;
            want = at->second;
            return true;
        };
        // (H109) a player's own first (its screen's element)
        const int who = g_open.empty() ? -1 : hud4::player_of(g_open.back().element.chunk);
        bool found = false;
        {
            std::lock_guard<std::mutex> hold(g_pictures_lock);
            const auto now = std::chrono::steady_clock::now();
            if (who >= 0 && who < 4 && now - g_player_pictures[who].when < std::chrono::milliseconds(200))
                found = in(g_player_pictures[who].pictures);
            // (H109) its own carousel's badges: the spare tiles' names (THUMBNAIL_CLOAK_n) are the same on every player's
            // screen, each showing its own car; one shared map gave every quarter the last selector's badges
            if (!found && who >= 0 && who < 4 && now - g_player_pictures[who].objects_when < std::chrono::milliseconds(200)) {
                if (in(g_player_pictures[who].objects)) found = true;
                else if (std::strncmp(name, "THUMBNAIL_CLOAK_", 16) == 0) return nullptr;
            }
        }
        // (H116) a bitmap object (FlailerObjectChunk::ObjectType +0x28: 2) by the texture it asks for
        if (!found && g_any_texture_pictures && !g_open.empty())
            if (const std::uint32_t chunk = g_open.back().element.chunk; chunk && guest::rd<std::uint8_t>(chunk + 0x28u) == 2u) {
                std::lock_guard<std::mutex> hold(g_pictures_lock);
                const auto at = g_texture_pictures.find(guest::rd<std::uint32_t>(chunk + 0x50u));
                if (at != g_texture_pictures.end()) want = at->second, found = true;
            }
        if (!found) {
            if (!pictures_on()) return nullptr;
            std::lock_guard<std::mutex> hold(g_pictures_lock);
            if (!in(g_pictures)) return nullptr;
        }
    }
    if (grow) *grow = want.grow;
    if (left) *left = want.left;
    if (fill) *fill = want.fill[0] != 0;
    if (want.fill[0]) return flat_swatch(want.fill[0], want.fill[1]);
    const std::string &file = want.file;
    // each file once, and again within half a second of it changing (scripts/badge_server.py's captures); nullptr: not there
    struct Loaded {
        TextureRef texture;
        std::filesystem::file_time_type written{};
        std::chrono::steady_clock::time_point looked{};
    };
    static std::map<std::pair<std::string, std::uint32_t>, Loaded> loaded;  // (per file, frame colour and tile or not)
    const auto now = std::chrono::steady_clock::now();
    Loaded &l = loaded[{file, want.border | (std::strncmp(name, "THUMBNAIL_", 10) == 0 ? 0x01000000u : 0u)}];
    if (l.looked != std::chrono::steady_clock::time_point{} && now - l.looked < std::chrono::milliseconds(500)) return l.texture;
    l.looked = now;
    std::error_code ec;
    const auto written = std::filesystem::last_write_time(file, ec);
    if (l.texture && !ec && written == l.written) return l.texture;
    l.written = written;
    l.texture = nullptr;
    TextureRef &t = l.texture;
    std::FILE *f = std::fopen(file.c_str(), "rb");
    if (!f) {
        std::fprintf(stderr, "[hud] no picture %s\n", file.c_str());
        return nullptr;
    }
    std::uint8_t head[8] = {};
    std::vector<std::uint8_t> px;
    int w = 0, h = 0;
    if (std::fread(head, 1, 8, f) == 8 && std::memcmp(head, "RGBA", 4) == 0) {
        w = head[4] | head[5] << 8, h = head[6] | head[7] << 8;
        px.resize(static_cast<std::size_t>(w) * h * 4);
        if (!w || !h || std::fread(px.data(), 1, px.size(), f) != px.size()) px.clear();
    }
    std::fclose(f);
    if (px.empty()) return nullptr;
    // on a canvas of the tile's shape (kCanvasW x kCanvasH: square on the screen, badge_server.py's capture size), the
    // picture fitted and centred (a capture already is that: copied as it is): every badge and its frame the tile's size,
    // the tile filled (the lead: "the standard size the game uses"; a badge never captured had its frame shrunk to it)
    constexpr int kCanvasW = 160, kCanvasH = 99;  // (23 x 22 GS pixels at 16:9: 1.61 on the screen)
    const bool tile = std::strncmp(name, "THUMBNAIL_", 10) == 0;  // (a carousel / list tile; others: the picture as it is)
    if (tile && (w != kCanvasW || h != kCanvasH)) {
        std::vector<std::uint8_t> canvas(static_cast<std::size_t>(kCanvasW) * kCanvasH * 4, 0);
        const float k = std::min(static_cast<float>(kCanvasW) / static_cast<float>(w), static_cast<float>(kCanvasH) / static_cast<float>(h));
        const float fw = static_cast<float>(w) * k, fh = static_cast<float>(h) * k;
        const float ox = (static_cast<float>(kCanvasW) - fw) / 2, oy = (static_cast<float>(kCanvasH) - fh) / 2;
        for (int y = 0; y < kCanvasH; ++y)
            for (int x = 0; x < kCanvasW; ++x) {
                const float sx = (static_cast<float>(x) + 0.5f - ox) / k - 0.5f, sy = (static_cast<float>(y) + 0.5f - oy) / k - 0.5f;
                if (sx < -0.5f || sy < -0.5f || sx > static_cast<float>(w) - 0.5f || sy > static_cast<float>(h) - 0.5f) continue;
                const int ix = std::clamp(static_cast<int>(std::floor(sx)), 0, w - 1), iy = std::clamp(static_cast<int>(std::floor(sy)), 0, h - 1);
                const int jx = std::min(ix + 1, w - 1), jy = std::min(iy + 1, h - 1);
                const float fx = std::clamp(sx - static_cast<float>(ix), 0.0f, 1.0f), fy = std::clamp(sy - static_cast<float>(iy), 0.0f, 1.0f);
                for (int ch = 0; ch < 4; ++ch) {
                    const auto at = [&](int xx, int yy) { return static_cast<float>(px[(static_cast<std::size_t>(yy) * w + xx) * 4 + ch]); };
                    const float top = at(ix, iy) + (at(jx, iy) - at(ix, iy)) * fx, bottom = at(ix, jy) + (at(jx, jy) - at(ix, jy)) * fx;
                    canvas[(static_cast<std::size_t>(y) * kCanvasW + x) * 4 + ch] = static_cast<std::uint8_t>(std::lround(top + (bottom - top) * fy));
                }
            }
        px = std::move(canvas);
        w = kCanvasW, h = kCanvasH;
    }
    // a clear texel round it: clamped, the quad's part outside the picture reads clear
    auto p = std::make_shared<PreparedTexture>();
    p->image.width = w + 2, p->image.height = h + 2;
    p->image.rgba.assign(static_cast<std::size_t>(w + 2) * (h + 2) * 4, 0);
    for (int y = 0; y < h; ++y)
        std::memcpy(&p->image.rgba[(static_cast<std::size_t>(y + 1) * (w + 2) + 1) * 4], &px[static_cast<std::size_t>(y) * w * 4], static_cast<std::size_t>(w) * 4);
    if (want.border) {
        // (the lead: "class specific borders") NFS's car tiles: a border about one GS pixel wide in the class colour and
        // a solid wedge of it in the top left corner (~0.28 of the width along the top, ~0.55 of the height down the left:
        // the lead's R1s; opaque as NFS's, the first try faded it); the wedge under the badge, the border over it. The
        // picture fills the tile (its shape: badge_server.py), so its edges are the tile's
        const float cr = static_cast<float>((want.border >> 16) & 0xFF), cg = static_cast<float>((want.border >> 8) & 0xFF), cb = static_cast<float>(want.border & 0xFF);
        const int bw = std::max(1, static_cast<int>(std::lround(w / 23.0f))), bh = std::max(1, static_cast<int>(std::lround(h / 21.0f)));
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                std::uint8_t *q = &p->image.rgba[(static_cast<std::size_t>(y + 1) * (w + 2) + x + 1) * 4];
                const bool edge = x < bw || x >= w - bw || y < bh || y >= h - bh;
                const float sw = static_cast<float>(x) / (0.28f * w) + static_cast<float>(y) / (0.55f * h);  // 0 corner .. 1 diagonal
                const float wedge = edge || sw < 1.0f ? 1.0f : 0.0f;
                const float a = q[3] / 255.0f;
                const float over = edge ? 1.0f : 1.0f - a;  // (the wedge under the badge)
                const float k = wedge * over;
                const float out_a = edge ? 1.0f : a + k;
                q[0] = static_cast<std::uint8_t>(std::lround(std::min(255.0f, (q[0] * a * (edge ? 0.0f : 1.0f) + cr * k) / std::max(out_a, 1e-3f))));
                q[1] = static_cast<std::uint8_t>(std::lround(std::min(255.0f, (q[1] * a * (edge ? 0.0f : 1.0f) + cg * k) / std::max(out_a, 1e-3f))));
                q[2] = static_cast<std::uint8_t>(std::lround(std::min(255.0f, (q[2] * a * (edge ? 0.0f : 1.0f) + cb * k) / std::max(out_a, 1e-3f))));
                q[3] = static_cast<std::uint8_t>(std::lround(std::min(255.0f, out_a * 255.0f)));
            }
    }
    p->alpha = 0x44, p->fix = 0;  // (Cs - Cd) * As + Cd
    p->alpha_test = true, p->linear = true, p->clamp_s = p->clamp_t = true, p->ok = true;
    std::fprintf(stderr, "[hud] picture %s: %dx%d, frame %06X\n", file.c_str(), w, h, want.border & 0xFFFFFFu);
    t = std::move(p);
    return t;
}

void fit_picture(GpuDraw::PolyVertex *v, int count, const TextureRef &picture, float pixel_aspect, bool tile, bool grow, bool left) {
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (int i = 0; i < count; ++i) x0 = std::min(x0, v[i].x), x1 = std::max(x1, v[i].x), y0 = std::min(y0, v[i].y), y1 = std::max(y1, v[i].y);
    if (x1 - x0 <= 0 || y1 - y0 <= 0 || !picture) return;
    if (!tile && left) {
        // (H109, the lead 2026-11-18: "make the custom big logos the same size that the vanilla game makes") a car's name
        // logo: its letters (the picture's opaque texels' box, its padding left out) as tall as NFS's own logo letters in
        // the box (kLetters of its height: OPEL / SPEEDSTER's, measured on the 4-way car select), from the box's left,
        // centred in its height; the quad becomes the letters' rectangle (it may reach past the box's right)
        constexpr float kLetters = 0.76f;
        const DecodedTexture &im = picture->image;
        int bx0 = im.width, by0 = im.height, bx1 = -1, by1 = -1;
        for (int y = 1; y + 1 < im.height; ++y)
            for (int x = 1; x + 1 < im.width; ++x)
                if (im.rgba[(static_cast<std::size_t>(y) * static_cast<std::size_t>(im.width) + static_cast<std::size_t>(x)) * 4 + 3] > 16)
                    bx0 = std::min(bx0, x), bx1 = std::max(bx1, x), by0 = std::min(by0, y), by1 = std::max(by1, y);
        if (bx1 < bx0) return;
        const float cw = static_cast<float>(bx1 + 1 - bx0), ch = static_cast<float>(by1 + 1 - by0), qh = y1 - y0;
        const float k = kLetters * qh / ch;
        const float nx0 = x0, nx1 = x0 + cw * k / pixel_aspect, ny0 = y0 + (qh - ch * k) / 2, ny1 = ny0 + ch * k;
        const float W = static_cast<float>(im.width), H = static_cast<float>(im.height);
        for (int i = 0; i < count; ++i) {
            const bool r = v[i].x > (x0 + x1) / 2, b = v[i].y > (y0 + y1) / 2;
            v[i].x = r ? nx1 : nx0, v[i].y = b ? ny1 : ny0;
            v[i].s = static_cast<float>(r ? bx1 + 1 : bx0) / W, v[i].t = static_cast<float>(b ? by1 + 1 : by0) / H, v[i].q = 1.0f;
        }
        return;
    }
    if (!tile) {
        // another object (H92: the car logo at the top): the picture fitted by its shape on the screen (a GS pixel is
        // pixel_aspect times as wide as tall), centred, the rest of the quad clear
        const float qw = x1 - x0, qh = y1 - y0;
        const float pw = static_cast<float>(picture->image.width - 2), ph = static_cast<float>(picture->image.height - 2);
        const float k = std::min(qw * pixel_aspect / pw, qh / ph);
        const float fw = pw * k / pixel_aspect, fh = ph * k;
        const float fx0 = x0 + (qw - fw) / 2, fy0 = y0 + (qh - fh) / 2;
        for (int i = 0; i < count; ++i) {
            const float u = (v[i].x - fx0) / fw, t = (v[i].y - fy0) / fh;
            v[i].s = (1.0f + u * pw) / (pw + 2.0f), v[i].t = (1.0f + t * ph) / (ph + 2.0f), v[i].q = 1.0f;
        }
        return;
    }
    // the spare objects' tiles are lower than NFS's own car tiles (23 x 17 GS pixels against NFS's 22 tall from the same
    // top: their borders measured in the lead's R1s 2026-11-16, rows 1123..1188 at 3x; 23 showed a row past the strip ends'
    // masks): grown down by that ratio of its own height (the height stays put while the strip slides; the width,
    // snapped to whole pixels, goes 22 / 23: sized by it, the badges changed size as they moved, the lead's R1s). The
    // picture (a canvas of the tile's shape, object_picture) fills the tile, as NFS's own pictures do
    // (only the car select's carousel: Select Rims' list tiles are placed at their size already, grown they hung below its
    // frame: the lead's R1s 10:15)
    constexpr float kGrow = 22.0f / 17.0f;
    const float grown = grow ? y0 + (y1 - y0) * kGrow : y1;
    for (int i = 0; i < count; ++i)
        if (v[i].y == y1) v[i].y = grown;
    {
        static int told = 0;
        if (told++ < 1) std::fprintf(stderr, "[hud] carousel tile %.1f x %.1f GS pixels grown to %.1f tall\n", x1 - x0, y1 - y0, grown - y0);
    }
    y1 = grown;
    const float qw = x1 - x0, qh = y1 - y0;
    const float pw = static_cast<float>(picture->image.width - 2), ph = static_cast<float>(picture->image.height - 2);
    for (int i = 0; i < count; ++i) {
        const float u = (v[i].x - x0) / qw, t = (v[i].y - y0) / qh;  // 0..1 over the tile = the picture's own texels
        v[i].s = (1.0f + u * pw) / (pw + 2.0f), v[i].t = (1.0f + t * ph) / (ph + 2.0f), v[i].q = 1.0f;
    }
}
bool bottom_grid() {
    if (g_open.empty() || g_open.back().element.name != "GRID" || !hud4::fitting()) return false;
    const int who = hud4::player_of(g_open.back().element.chunk);
    if (who < 0) return false;
    int column = 0, row = 0, source = 0, height = 0;
    hud4::quarter(who, &column, &row, &source, &height);
    return source == 1 && column >= 0;
}

const char *element_name() { return g_open.empty() ? "" : g_open.back().element.name.c_str(); }
int element_player() { return g_open.empty() ? -1 : hud4::player_of(g_open.back().element.chunk); }

void element_quad(std::uint32_t marker, float x0, float x1, float y0, float y1, float aspect, int screen_width) {
    Element &e = g_open.back().element;
    e.markers.push_back(marker);
    native::hold_marker(marker, true);  // (until the element's end: its place is decided there)
    e.x0 = std::min(e.x0, x0), e.x1 = std::max(e.x1, x1), e.y0 = std::min(e.y0, y0), e.y1 = std::max(e.y1, y1);
    e.aspect = aspect, e.width = screen_width;
}

void frame_end() {
    menu_screen();  // NFS_HUD_LOG: the menu screen, when it changes
    fit_rows();  // (H109)
    std::vector<Element> all;
    all.swap(g_frame);
    const bool blueprint_seen = g_blueprint_seen;
    g_blueprint_seen = false;
    if (all.empty()) return;
    const std::size_t n = all.size();
    std::vector<std::size_t> root(n);
    for (std::size_t i = 0; i < n; ++i) root[i] = i;
    const auto find = [&](std::size_t i) {
        while (root[i] != i) i = root[i] = root[root[i]];
        return i;
    };
    std::vector<bool> full(n);
    bool swatches = false;  // (the car select's paint column: SWATCH_FRAME, SWATCH_0 .. 9 and its two arrows)
    for (const Element &e : all) swatches = swatches || e.name.rfind("SWATCH_", 0) == 0;
    for (std::size_t i = 0; i < n; ++i) {
        const Element &e = all[i];
        // the menus' blueprint wireframes (FADING_BP_OBJECT, the cars drawn behind the menus: the lead, to the screen's
        // edges like the colour swatches) join no row either: each placed by its own middle (left / centre / right)
        // (2026-12-24, the lead's R1s: a locked car's LOCKED panel took the paint column into its rows, the column jumped left
        // onto it) neither do the car select's paint swatches and their arrows
        full[i] = place(e.x0, e.x1, e.aspect / kAspect2d, e.width) == kFull || e.name.find("_BP_OBJECT") != std::string::npos ||
                  e.name.rfind("SWATCH_", 0) == 0 || (swatches && (e.name == "UP_ARROW" || e.name == "DOWN_ARROW"));
    }
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = i + 1; j < n; ++j) {
            if (full[i] || full[j]) continue;
            const Element &a = all[i], &b = all[j];
            const float ha = a.y1 - a.y0, hb = b.y1 - b.y0, f = a.aspect / kAspect2d;
            const float overlap = std::min(a.y1, b.y1) - std::max(a.y0, b.y0);
            const float gap = (std::max(a.x0, b.x0) - std::min(a.x1, b.x1)) / f;  // < 0: they overlap across
            if (overlap > 0.5f * std::min(ha, hb) && gap <= std::max(ha, hb)) root[find(i)] = find(j);
        }
    bool blueprints = blueprint_seen;  // the main menu's screens: its blueprint wireframes are drawn behind
    for (const Element &e : all) blueprints = blueprints || e.name.find("_BP_OBJECT") != std::string::npos;
    float help_y0 = 1e9f, help_y1 = -1e9f;  // the help popup's height, when one is up
    for (const Element &e : all)
        if (e.name.rfind("HELP_", 0) == 0) help_y0 = std::min(help_y0, e.y0), help_y1 = std::max(help_y1, e.y1);
    std::map<std::size_t, std::vector<std::size_t>> rows;
    for (std::size_t i = 0; i < n; ++i) rows[find(i)].push_back(i);
    unsigned missed = 0;
    for (const auto &[r, members] : rows) {
        float x0 = 1e9f, x1 = -1e9f;
        for (const std::size_t i : members) x0 = std::min(x0, all[i].x0), x1 = std::max(x1, all[i].x1);
        const Element &first = all[members.front()];
        const float f = first.aspect / kAspect2d;
        // a row of several elements wide enough to pass for a background (logos chained across the screen) is not
        // stretched: centred, its pieces keep their shapes
        Place p = place(x0, x1, f, first.width);
        if (p == kFull && members.size() > 1) p = kCentre;
        // a menu in a race (pause, the starting grid, race over: a centred 4:3 menu over the race) moves as one: every
        // row with it except those at the screen's left or right edge (the logo, "next"); by its own middle a short text
        // was placed left of its column (the starting grid's "BMW Z8", the lead)
        // (the edge ones are above or below the menu's panel: the logo at the top, "next" / "previous" at the bottom; a
        // 448-line screen from GS y 1824: the starting grid's names start at the left edge inside the panel)
        if (!front_end() && (p == kLeft || p == kRight)) {
            float y0 = 1e9f, y1 = -1e9f;
            for (const std::size_t i : members) y0 = std::min(y0, all[i].y0), y1 = std::max(y1, all[i].y1);
            if (y1 > 1824.0f + 110.0f && y0 < 1824.0f + 370.0f) p = kCentre;
        }
        // (2026-12-24, the lead: "on the main menu the icon is correct, but later it jumps to the edge of the screen") the
        // menus' button hint at the bottom left ("(Circle) Help"): on the main menu it joins a row and moves with the menu, alone
        // on the other screens it went to the wide screen's left edge. In the front end a small row in the 4:3 picture's
        // bottom left (its lowest fifth) moves with the menu
        if (front_end() && p == kLeft && (x1 - x0) / f < 120.0f) {
            float y0 = 1e9f;
            for (const std::size_t i : members) y0 = std::min(y0, all[i].y0);
            if (y0 > 1824.0f + 0.8f * 448.0f) p = kCentre;
        }
        // a row that reaches the 4:3 screen's right edge from on screen (a popup panel, sliding in or at rest) stays
        // centred: by its middle it flipped to the right (or, near its end, the left) while sliding, the whole popup
        // jumping across (the lead)
        if ((p == kRight || p == kLeft) && x1 / f >= static_cast<float>(first.width) - 4.0f && x0 / f < static_cast<float>(first.width) - 4.0f) p = kCentre;
        // a blueprint wireframe touching a side of the 4:3 screen keeps to that side of the wide one
        if (p != kFull && first.name.find("_BP_OBJECT") != std::string::npos) {
            const float w = static_cast<float>(first.width);
            if (x0 / f <= 4.0f) p = kLeft;
            else if (x1 / f >= w - 4.0f) p = kRight;
        }
        note(members.size() > 1 ? "a row of elements" : first.function, first.name + (members.size() > 1 ? " +" + std::to_string(members.size() - 1) : ""), x0, x1,
             f, p);
        const float base = 2048.0f - static_cast<float>(first.width >> 1);
        // a box drawn as pieces edge to edge up to the 4:3 right edge (Championship's reward fade: BLURB_BOX, then its cap
        // BOOGLE at the edge): stretched as one, about its left end, so it fills the widened window with its cap at the
        // end (the lead); not on the main menu's screens (its window keeps its layout)
        std::set<std::size_t> chain;
        float chain_x0 = 1e9f, chain_x1 = -1e9f;
        if (!blueprints && p == kCentre) {
            const float wf = static_cast<float>(first.width);
            const auto plain = [&](const Element &e) {  // not text, not the thumbnail strip (car / track thumbnails, its film, divider)
                return e.name.find("TEXT") == std::string::npos && e.name.find("TITLE") == std::string::npos && e.name.rfind("THUMBNAIL", 0) != 0 &&
                       e.name.rfind("TN_", 0) != 0 && e.name != "ORANGELINE" && e.name.find("FILM") == std::string::npos;
            };
            for (const std::size_t i : members)
                if (all[i].x1 / f >= wf - 4.0f && (all[i].x1 - all[i].x0) / f < 0.25f * wf && plain(all[i])) chain.insert(i);
            for (bool grew = !chain.empty(); grew;) {
                grew = false;
                for (const std::size_t j : members) {
                    if (chain.count(j) || !plain(all[j])) continue;
                    for (const std::size_t i : chain) {
                        const Element &a = all[i], &b = all[j];
                        const float overlap = std::min(a.y1, b.y1) - std::max(a.y0, b.y0);
                        if (std::abs(b.x1 - a.x0) <= 2.0f * f && overlap > 0.5f * std::min(a.y1 - a.y0, b.y1 - b.y0)) {
                            chain.insert(j), grew = true;
                            break;
                        }
                    }
                }
            }
            if (chain.size() < 2) chain.clear();
            for (const std::size_t i : chain) chain_x0 = std::min(chain_x0, all[i].x0), chain_x1 = std::max(chain_x1, all[i].x1);
        }
        for (const std::size_t i : members) {
            unsigned lost = 0;
            // a menu's panel stays where the game puts it; its bars that run to the 4:3 screen's right edge are lengthened
            // on their right by the amount the panel moved, so at rest they end on the wide screen's edge, their texture
            // stretched evenly (the lead: popups and the pause menu extended to the right, not moved aside). The same in
            // every frame of a popup's slide: the panel moves rigidly and its bars keep their shape (smooth). A bar is a
            // wide piece reaching the edge or beyond (not the thumbnails' film strip), or one seen so before (by name);
            // texts and button icons only move. The main menu's own window (its masks, selection and item texts, on the
            // screens with blueprints behind) keeps its layout (the lead): there only the popups' bars (by name)
            const float w = static_cast<float>(first.width);
            const Element &e = all[i];
            // (TEXTPOLY: the locked panel's body; SCROLL_TEXT_CLIP: the bar a menu's description scrolls in)
            const bool text = (e.name.find("TEXT") != std::string::npos && e.name.find("TEXTPOLY") == std::string::npos &&
                               e.name.find("_CLIP") == std::string::npos) || e.name.find("BUTTON") != std::string::npos ||
                              e.name.find("TITLE") != std::string::npos || e.name.find("MENUITEM") != std::string::npos;
            // a popup bar by its name's parts (TOPBG, LOCKEDHEAD_BGBLUE, SELECTLAP_LOWERBAR, HELP_BACKING_LINE_1, ...); not a
            // thumbnail (THUMBNAIL_BARCHETTA: the Ferrari's logo was stretched) nor the main menu's WHITEOUT_BAR / *SCORE
            const bool popup_bar = [&] {
                if (e.name.rfind("THUMBNAIL", 0) == 0 || e.name.rfind("TN_", 0) == 0 || e.name == "WHITEOUT_BAR" ||
                    e.name == "ORANGELINE")  // the thumbnail strip's divider between car groups, scrolling past the edge
                    return false;
                std::size_t at = 0;
                while (at <= e.name.size()) {
                    const std::size_t end = std::min(e.name.find('_', at), e.name.size());
                    const std::string part = e.name.substr(at, end - at);
                    const auto ends = [&](const char *t) { const std::size_t n = std::strlen(t); return part.size() >= n && part.compare(part.size() - n, n, t) == 0; };
                    if (part.rfind("BG", 0) == 0 || ends("BG") || ends("BAR") || part == "BACKING" || (ends("LINE") && part.find("SCORE") == std::string::npos))
                        return true;
                    at = end + 1;
                }
                return false;
            }();
            // the help popup's body has no name: a NONAME piece is part of it when a help popup
            // is up, the piece runs past the 4:3 edge (clipped there; the main menu's window ends inside it) and starts
            // within the help's height
            const bool help_body = help_y1 > help_y0 && e.name == "NONAME" && e.x1 / f > w + 0.5f &&
                                   e.y0 >= help_y0 - 2.0f && e.y0 <= help_y1 + 40.0f;  // its bottom line just below
            const bool touching = e.x1 / f >= w - 4.0f && (e.x1 - e.x0) / f >= 0.25f * w;
            static std::set<std::string> bars;  // bars seen reaching the edge
            if (touching && !text && !blueprints && e.name != "NONAME") bars.insert(e.name);
            // a popup bar by name counts from its first frame at the edge, however narrow (the game clips it there while it
            // slides in: it stayed short of the wide edge for its first frames, the lead)
            const bool at_edge = e.x1 / f >= w - 4.0f;
            const bool extend = p == kCentre && !text &&
                                (blueprints ? (popup_bar || help_body) && at_edge : touching || ((popup_bar || help_body || bars.count(e.name) != 0) && at_edge));
            const float s = shift_for(p, f, first.width);
            if (log_on() && e.x1 / f >= 0.6f * w) {  // the pieces in the right part of the screen, once each: lengthened or not
                static std::set<std::string> seen;
                char key[200];
                std::snprintf(key, sizeof key, "%s %.0f..%.0f y %.0f..%.0f %s%s", e.name.c_str(), static_cast<double>(e.x0 / f), static_cast<double>(e.x1 / f),
                              static_cast<double>(e.y0), static_cast<double>(e.y1), kPlaceNames[p], extend ? " lengthened" : "");
                if (seen.insert(key).second) std::fprintf(stderr, "[hud] frame %llu: right part: %s\n", static_cast<unsigned long long>(ps2::frame_count()), key);
            }
            // the thumbnail strip's pieces gone past the 4:3 screen's right edge (the strip slides out when the car info
            // opens) stay past the wide one's: moved by the centre shift they came into view in the widened part (the
            // divider stayed on screen, the lead)
            const bool strip = e.name.rfind("THUMBNAIL", 0) == 0 || e.name.rfind("TN_", 0) == 0 || e.name == "ORANGELINE" ||
                               e.name.find("FILM") != std::string::npos;
            const bool hidden = strip && p == kCentre && e.x0 / f >= w - 0.5f;
            for (const std::uint32_t m : all[i].markers)
                lost += hidden ? !shift_marker_x(m, shift_for(kRight, f, first.width), 1.0f, base)
                      : chain.count(i) ? !extend_marker_x(m, s, base + chain_x0, base + chain_x1, base + chain_x1 + 2.0f * s)
                      : extend         ? !extend_marker_x(m, s, base + e.x0, base + e.x1, base + e.x1 + 2.0f * s)
                               : !shift_marker_x(m, s, p == kFull ? f : 1.0f, base);
            missed += lost;
            if (lost && log_on()) ++g_lost[all[i].name + (lost == all[i].markers.size() ? " (all)" : " (part)")];
        }
    }
    // NFS_HUD_LOG=1: which elements the GS drew before the frame's end, every 120 frames (frames with a loss / elements)
    static unsigned frames = 0, lossy = 0;
    lossy += missed != 0;
    if (log_on() && ++frames % 120 == 0) {
        std::string line;
        for (const auto &[name, count] : g_lost) line += " " + name + " x" + std::to_string(count);
        std::fprintf(stderr, "[hud] frame %llu: %u of the last 120 front-end frames lost quads:%s\n",
                     static_cast<unsigned long long>(ps2::frame_count()), lossy, line.c_str());
        g_lost.clear(), lossy = 0;
    }
    if (missed && log_on()) {  // markers the GS had drawn before the frame's end: those quads stayed squeezed
        static unsigned told = 0;
        if (told++ < 20) std::fprintf(stderr, "[hud] frame %llu: %u front-end quads drawn before the frame's end (not placed)\n",
                                      static_cast<unsigned long long>(ps2::frame_count()), missed);
    }
}

void place_quad(GpuDraw::PolyVertex *v, int count, float x0, float x1, float aspect, int screen_width, bool render_target) {
    const float f = aspect / kAspect2d;
    if (f >= 0.999f) return;
    if (!render_target) {  // left as it is (one by one it would come apart from its neighbours)
        if (log_on()) {
            static unsigned long long frame = ~0ull;
            static unsigned count_ = 0;
            ++count_;
            if (ps2::frame_count() / 60 != frame) {
                if (frame != ~0ull && count_) std::fprintf(stderr, "[hud] %u 2D quads outside any element in the last second (left as they are)\n", count_);
                frame = ps2::frame_count() / 60, count_ = 0;
            }
        }
        return;
    }
    const Place p = place(x0, x1, f, screen_width);
    note("ePoly::Render (render target: the mirror)", "", x0, x1, f, p);
    if (!on()) return;
    const float base = 2048.0f - static_cast<float>(screen_width >> 1), s = shift_for(p, f, screen_width);
    for (int i = 0; i < count; ++i)
        v[i].x = p == kFull ? static_cast<float>(static_cast<std::int32_t>(((v[i].x - base) / f + base) * 16.0f) & ~0xF) / 16.0f : v[i].x + s;
}

}  // namespace native::hud_layout

NFS_NATIVE(game::FlailerRenderManager_RenderFlailerText_hook, "FlailerRenderManager::RenderFlailerText", native::hud_layout::render_text);
NFS_NATIVE(game::FlailerRenderManager_RenderSingleFlailerBitmap_hook, "FlailerRenderManager::RenderSingleFlailerBitmap", native::hud_layout::render_single_bitmap);
NFS_NATIVE(game::FlailerRenderManager_RenderFlailerBitmap_hook, "FlailerRenderManager::RenderFlailerBitmap", native::hud_layout::render_bitmap);
NFS_NATIVE(game::FlailerRenderManager_RenderTextIntoRectangle_hook, "FlailerRenderManager::RenderTextIntoRectangle", native::hud_layout::render_text_rect);
NFS_NATIVE(game::FlailerStrip_Render_hook, "FlailerStrip::Render", native::hud_layout::render_strip);
NFS_NATIVE(game::tEventGroup_RenderConnectionBar_hook, "tEventGroup::RenderConnectionBar", native::hud_layout::render_connection_bar);
NFS_NATIVE(game::tEventTreeView_RenderIndicator_hook, "tEventTreeView::RenderIndicator", native::hud_layout::render_indicator);
