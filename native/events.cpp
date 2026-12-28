// Modern mode (the lead 2026-11-16: "make it so that all events of both championships are unlocked"): every event of the
// Hot Pursuit and the Ultimate Racer trees, and the bonus event both lead to, playable from the start.
//
// EventInfo::GetStatus(this, EventGoal *goal) answers an event's status (eEventStatus: 0 LOCKED, 1 UNTRIED, 2 INPROGRESS,
// 3 FAILED, 4 PASSED): LOCKED when none of the goals leading to it is passed (event 32, the bonus: when the last event of
// either tree is not passed), else its state's. The game's own debug switch UnlockAllEvents makes it answer PASSED for
// every event (everything shown as won); here the game's own code runs and only a LOCKED answer becomes UNTRIED, so the
// events open and the player's own results (tried, failed, passed, the rewards they unlock) stay as they are.
// Original mode: the game's own code alone (the hook returns at once).
// The release's GetStatus differs from the beta's (symbols.txt release=port): this only wraps it, so either build's runs.
//
// S1 (the lead 2026-11-16, M-102): a custom Championship event, number 33 (its data: the helper's LoaderEventTree hook),
// on the level of events 2 and 3 and equidistant from both: under event 1 (no goals, so no parent and no line from event 1:
// the lead; its Generation set to 1 here, the tree's own lines unchanged), x = 1040 (event 33 has no cell in the tree's ASCII
// art: ChampTreeLeafHOffsets[32] set here). Shown as "S1" (its box's number, its "S" made by event_letters.cpp, and the
// details' "Event S1").
// Unlocked when events 2 AND 3 are both passed (the game's own rule is OR); kept unlocked for testing: NFS_S1_LOCKED=1
// applies the rule. Drawn like the vanilla game when locked (red lines, or grey under the fog of war; the vanilla panel),
// in BLUE when unlocked: its own render with BarUnlockedColor / EventPanelDefaultColor swapped for blue, and two lines of our
// own from events 2 and 3 (RenderHLine at the leaves' height, edge to edge). The blue matches the game's green (0, 80, 0) and
// red (60, 0, 0): one dark channel at alpha 80, a touch of green so it does not sink into the grid: (0, 24, 80, 80); the
// panel a gentle blue tint of the neutral (128, 128, 128): (76, 100, 128, 128).

#include "exact_parse.hpp"
#include "paths.hpp"
#include "events.hpp"
#include "lan_menu.hpp"
#include "release_build.hpp"
#include "save_file.hpp"
#include "settings_menu.hpp"
#include "car_classes.hpp"
#include "event_letters.hpp"
#include "hud_layout.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "game/game.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <array>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <functional>

namespace native::events {

namespace {

constexpr std::uint32_t kLocked = 0, kUntried = 1, kPassed = 4;
constexpr std::int32_t kS1 = 33;
constexpr float kS1X = 1040.0f;  // column 8 x PixelsPerCharacter 130: under event 1, between 2 (520) and 3 (1560)
constexpr float kBlue[4] = {0.0f, 24.0f, 80.0f, 80.0f}, kPanelBlue[4] = {76.0f, 100.0f, 128.0f, 128.0f};
// (H104) yellow, the same way (the lead: "in the game's vibe"): one warm channel pair at the green's brightness, alpha 80;
// the panel a gentle yellow tint of the neutral (128, 128, 128)
constexpr float kYellow[4] = {80.0f, 64.0f, 0.0f, 80.0f}, kPanelYellow[4] = {128.0f, 120.0f, 84.0f, 128.0f};
// (H104, the lead's layout) the Championship's columns (x = column x PixelsPerCharacter 130) by event number 1..32, the
// greens re-spaced to make room for the blues between them; rows 9 / 10 (events 31 / 32) under event 30:
//   row 1:         g                  y      1
//   row 2:     g   b   g              y      2 3
//   row 3:   g b g b g b g b g        y      4-8
//   row 4:  g b g b g b g b g b g     y      9-14
//   row 5:  g b g b g b g b g b g b g y      15-21
//   row 6:  g b g b g b g b g  b  g   y      22-27
//   row 7:     g   b   g              y      28 29
//   row 8 / 9 / 10:  g (30, 31, 32: the finals and the bonus event)
// a blue sits half-way between its two greens; the yellows in one column at the right
constexpr int kGreenColumn[33] = {0, 8, 4, 12, 2, 6, 10, 14, 18, 1, 5, 9, 13, 17, 21, 0, 4, 8, 12, 16, 20, 24, 0, 4, 8, 12, 16, 22, 4, 12, 8, 8, 8};
constexpr float kColumn = 130.0f, kYellowColumn = 27.0f, kRowSpacing = 350.0f;
float column_x(int number) {
    if (number >= 1 && number <= 32) return kColumn * static_cast<float>(kGreenColumn[number]);
    if (const ExtraEvent *x = extra_event(number)) {
        if (x->kind == 'y') return kColumn * kYellowColumn;
        // (H107) a blue with one neighbour (row 7's outer A's): half a gap of its row's greens beyond it
        if (!x->left || !x->right) return x->left ? column_x(x->left) + kColumn * 4.0f : column_x(x->right) - kColumn * 4.0f;
        return (column_x(x->left) + column_x(x->right)) * 0.5f;
    }
    return 0.0f;
}
// (guest scratch for our calls: two bounding-box vectors, the blue for the lines)
constexpr std::uint32_t kBoxMin = native::modern_memory::kScratch + 0xFC0u, kBoxMax = kBoxMin + 8u, kBlueAt = kBoxMin + 0x10u;
// a leaf's event in the Championship tree (EventTree::nType +0x8: 0 eTREE_CHAMPIONSHIP) or (2026-12-22, the lead: blue events
// in Hot Pursuit too) the Hot Pursuit tree (1, eTREE_HOTPURSUIT: the same rows of 1, 2, 5, 6, 7, 6, 2, 1, 1, 1 events as the
// Championship, so the same layout), Modern mode; 0: none / not it
std::uint32_t champ_info(std::uint32_t leaf) {
    if (!leaf || !native::modern_mode::on()) return 0;
    const std::uint32_t info = ps2::ld32(leaf + 0x14u), tree = info ? ps2::ld32(info) : 0;  // tEventLeaf::pInfo, EventInfo::pTree
    return tree && ps2::ld32(tree + 0x8u) <= 1u ? info : 0;
}
void return_float(ps2::Cpu &c, float v) { std::memcpy(&c.f[0], &v, 4); }
int custom_index(std::uint32_t info);  // (the Custom tree's: below)
void use_tree_of(std::uint32_t info);  // (2026-12-22) the tree an EventInfo is in becomes g_t (its new events' classes, texts: below)

float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }
void stf(std::uint32_t a, float v) { std::uint32_t w; std::memcpy(&w, &v, 4); ps2::st32(a, w); }

// a guest function's int answer: a0..a2 given (the caller's registers kept)
std::uint32_t call_int(ps2::Cpu &c, std::uint32_t fn, std::uint32_t a0, std::uint32_t a1 = 0, std::uint32_t a2 = 0) {
    const ps2::Reg128 keep[4] = {c.r[4], c.r[5], c.r[6], c.r[31]};
    c.r[4].sd[0] = static_cast<std::int32_t>(a0), c.r[5].sd[0] = static_cast<std::int32_t>(a1), c.r[6].sd[0] = static_cast<std::int32_t>(a2);
    {
        ps2::NoUnwind hold;
        ps2::call(c, fn, 32);
    }
    const std::uint32_t v = c.r[2].w[0];
    c.r[4] = keep[0], c.r[5] = keep[1], c.r[6] = keep[2], c.r[31] = keep[3];
    return v;
}

bool g_s1_drawing = false;      // a blue new event's leaf drawing now, unlocked (its panel blue: compose.cpp)
bool g_yellow_drawing = false;  // (H104) a yellow one's (its panel yellow)
constexpr std::uint32_t kS1String = native::modern_memory::kScratch + 0xFE0u;  // a new event's box text "S<n>" (guest, 8 bytes)

bool is_s1(std::uint32_t info) { return info && static_cast<std::int8_t>(ps2::ld8(info + 0x28u)) == kS1; }  // EventInfo::nNumber
// (H104) the new event (events.hpp kExtraEvents) an EventInfo is; nullptr: a game event (or none)
const ExtraEvent *extra(std::uint32_t info) { return info ? extra_event(static_cast<std::int8_t>(ps2::ld8(info + 0x28u))) : nullptr; }
int g_render_number = 0;  // the new event whose leaf draws now (its box's number -> "S<n>"); 0: none
int g_blurb_number = 0;   // the new event the details blurb redraws ("Event %d" -> "Event S<n>"); 0: none
int g_raced_number = 0;  // (2026-12-23) the event set up last (set_race): a new one's results say its label, not its number (text())

// (the release, cut 1) the events earned: the release, unless its Graphics page's Unlock All row is on (the lead 2026-12-24)
// (the lead 2026-12-25: "The graphics page is the end all say all") the development build too
bool earned() { return !native::settings_menu::everything_unlocked(); }

bool get_status(ps2::Cpu &c) {
    static bool reentry = false;  // (GetStatus asks itself for the bonus event's prerequisites: those run as they are)
    if (reentry || !native::modern_mode::on()) return false;
    const std::uint32_t self = c.r[4].w[0], goal = c.r[5].w[0];  // (before the call: it does not keep a0 / a1)
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::EventInfo_GetStatus, 32);
        reentry = false;
    }
    c.r[31] = ra;
    // the new events' rules (NFS_S1_LOCKED=1; else kept open for testing, as every event in Modern mode): a blue one opens
    // when BOTH its neighbours are passed, a yellow one when every green and blue event of its row is passed (H104)
    // (the release: on - cut 1, the events earned again; the lead 2026-12-24)
    static const bool rules_set = [] { const char *v = std::getenv("NFS_S1_LOCKED"); return v && *v == '1'; }();
    const bool rules = rules_set || earned();
    if (const ExtraEvent *x = rules && goal == 0 ? extra(self) : nullptr) {
        const ps2::Reg128 answer = c.r[2];
        const std::uint32_t tree = ps2::ld32(self);  // EventInfo::pTree
        // (the game's own answer for the events asked: passed is their stored result, whatever their lock)
        const auto passed = [&](int number) {
            const std::uint32_t e = call_int(c, game::EventTree_GetEventNumber, tree, static_cast<std::uint32_t>(number));
            return e && call_int(c, game::EventInfo_GetStatus, e) == kPassed;
        };
        reentry = true;
        bool open = true;
        if (x->kind == 'b') {
            open = (!x->left || passed(x->left)) && (!x->right || passed(x->right));  // (H107: 0 = no neighbour that side)
        } else {
            for (int g = x->left; open && g <= x->right; ++g) open = passed(g);
            for (const ExtraEvent &b : kExtraEvents)
                if (open && b.kind == 'b' && b.row == x->row) open = passed(b.number);
        }
        reentry = false;
        c.r[2] = answer;
        if (!open) {
            c.r[2].sd[0] = kLocked;
            return true;
        }
    }
    // (2026-12-23, the lead's R1: Hot Pursuit's S4 "Failed") NFS_EVENTS_STATE_LOG=1: a new event's state as asked
    static const bool state_log = std::getenv("NFS_EVENTS_STATE_LOG") != nullptr;
    if (const ExtraEvent *x = state_log ? extra(self) : nullptr) {
        static std::set<std::uint32_t> told;
        if (told.insert(self).second) {
            const std::uint32_t st = ps2::ld32(self + 4u), tree = ps2::ld32(self);
            std::fprintf(stderr, "[events] state: info 0x%08X tree %u event %d kind %u status %u pState 0x%08X bytes %08X %08X %08X %08X goal %u\n", self, tree ? ps2::ld32(tree + 8u) : 9u,
                         x->number, ps2::ld8(self + 0x29u), c.r[2].w[0], st, st ? ps2::ld32(st) : 0, st ? ps2::ld32(st + 4u) : 0, st ? ps2::ld32(st + 8u) : 0,
                         st ? ps2::ld32(st + 12u) : 0, goal);
        }
    }
    if (c.r[2].w[0] == kLocked && !earned()) {  // (the release: a locked event stays locked - cut 1; its Unlock All row opens them)
        c.r[2].sd[0] = kUntried;
        static int told = 0;
        if (told++ < 3) std::fprintf(stderr, "[events] a locked event answers untried (Modern mode: every event open)\n");
    }
    return true;
}

// tEventLeaf::GetDefaultHPos(this) / GetDefaultVPos(this): (H104) the Championship's x from the lead's layout (the game's
// ChampTreeLeafHOffsets float[48] from its ASCII art: too small for 61 events, the greens re-spaced); the new events' y from
// their rows (they have no parents: their Generation would be 0), their Generation set for the pad's left / right
bool default_hpos(ps2::Cpu &c) {
    const std::uint32_t info = champ_info(c.r[4].w[0]);
    if (!info) return false;
    if (const int k = custom_index(info); k >= 0) {  // (the Custom tree: rows of 8, four columns apart)
        static int told = 0;
        if (told++ < 8) std::fprintf(stderr, "[events] the Custom tree's leaf %d placed\n", k);
        return_float(c, kColumn * 4.0f * static_cast<float>(k % 8));
        return true;
    }
    return_float(c, column_x(static_cast<std::int8_t>(ps2::ld8(info + 0x28u))));  // EventInfo::nNumber
    return true;
}
bool default_vpos(ps2::Cpu &c) {
    const std::uint32_t leaf = c.r[4].w[0], info = champ_info(leaf);
    if (const int k = custom_index(info); k >= 0) {
        ps2::st32(leaf + 0x1Cu, static_cast<std::uint32_t>(k / 8));  // Generation: its row
        return_float(c, kRowSpacing * static_cast<float>(k / 8));
        return true;
    }
    const ExtraEvent *x = extra(info);
    if (!x) return false;
    ps2::st32(leaf + 0x1Cu, static_cast<std::uint32_t>(x->row - 1));  // tEventLeaf::Generation
    return_float(c, kRowSpacing * static_cast<float>(x->row - 1));
    return true;
}

// tEventTreeView::MaybeChangeLeaf(this, int direction): (H104, the lead: "traverse up and down a blue / yellow event") up (2)
// / down (-2) follow a leaf's Parents / Children, which the new events do not have: from a new event, the leaf of the row
// above / below whose x is the closest is chosen. The game's own change then runs (its highlight, blurb, logos, sounds):
// its left move (-1) with the current leaf put for a moment on the target's row just right of it, then put back
// (tEventTreeView +0x8 Leaves, +0x18 CurrentLeaf; tEventLeaf +0x1C Generation, +0x30 Center.x)
bool maybe_change_leaf(ps2::Cpu &c) {
    static bool reentry = false;
    const std::int32_t direction = static_cast<std::int32_t>(c.r[5].w[0]);
    if (reentry || (direction != 2 && direction != -2)) return false;
    const std::uint32_t view = c.r[4].w[0], leaf = view ? ps2::ld32(view + 0x18u) : 0;
    if (!extra(champ_info(leaf)) && custom_index(champ_info(leaf)) < 0) return false;
    const std::int32_t gen = static_cast<std::int32_t>(ps2::ld32(leaf + 0x1Cu)), want = gen + (direction == 2 ? -1 : 1);
    const float x = ldf(leaf + 0x30u);
    std::uint32_t best = 0;
    float best_dx = 1e30f;
    const std::uint32_t head = view + 0x8u;
    std::uint32_t node = ps2::ld32(head);
    for (int k = 0; node && node != head && k < 256; node = ps2::ld32(node), ++k) {
        if (static_cast<std::int32_t>(ps2::ld32(node + 0x1Cu)) != want) continue;
        const float dx = std::fabs(ldf(node + 0x30u) - x);
        if (dx < best_dx) best_dx = dx, best = node;
    }
    if (!best) {
        c.r[2].sd[0] = 0;  // (no row there: no move)
        return true;
    }
    const std::uint32_t kept_gen = ps2::ld32(leaf + 0x1Cu), kept_x = ps2::ld32(leaf + 0x30u);
    ps2::st32(leaf + 0x1Cu, static_cast<std::uint32_t>(want));
    stf(leaf + 0x30u, ldf(best + 0x30u) + 0.5f);
    const ps2::Reg128 ra = c.r[31];
    c.r[5].sd[0] = -1;
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::tEventTreeView_MaybeChangeLeaf, 32);
        reentry = false;
    }
    c.r[31] = ra;
    ps2::st32(leaf + 0x1Cu, kept_gen), ps2::st32(leaf + 0x30u, kept_x);
    return true;  // (v0: the game's answer)
}

// tEventLeaf::Render(this, bMatrix4 *matrix, float alpha): a new event's leaf (H104: blue b / yellow y; S1 the first blue)
// drawn in its colour when unlocked (its own render with the game's unlocked-line and panel colours swapped, the green
// panel recoloured: compose.cpp), as the vanilla game's when locked; a blue's two lines from its neighbouring greens
bool leaf_render_s1(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry || !native::modern_mode::on()) return false;
    const std::uint32_t leaf = c.r[4].w[0], matrix = c.r[5].w[0];
    const std::uint32_t info = champ_info(leaf);
    const ExtraEvent *x = extra(info);
    if (!x) return false;
    const bool yellow = x->kind == 'y';
    const float *line_colour = yellow ? kYellow : kBlue, *panel_colour = yellow ? kPanelYellow : kPanelBlue;
    ps2::st32(leaf + 0x1Cu, static_cast<std::uint32_t>(x->row - 1));  // tEventLeaf::Generation (its row; no parent)
    const bool unlocked = call_int(c, game::EventInfo_GetStatus, info) >= kUntried;
    // its own render: the game's colours swapped for its own while it draws (and put back)
    std::array<std::uint32_t, 8> kept{};
    for (int k = 0; k < 4; ++k)
        kept[static_cast<std::size_t>(k)] = ps2::ld32(game::BarUnlockedColor + 4u * k), kept[static_cast<std::size_t>(4 + k)] = ps2::ld32(game::EventPanelDefaultColor + 4u * k);
    if (unlocked)
        for (int k = 0; k < 4; ++k) stf(game::BarUnlockedColor + 4u * k, line_colour[k]), stf(game::EventPanelDefaultColor + 4u * k, panel_colour[k]);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        g_s1_drawing = unlocked && !yellow, g_yellow_drawing = unlocked && yellow;  // (compose.cpp: its green panel recoloured)
        if (unlocked) native::hud_layout::s1_begin(yellow);  // (H104: its strips are drawn later: tagged)
        ps2::call(c, game::tEventLeaf_Render, 32);
        if (unlocked) native::hud_layout::s1_end(yellow);
        g_s1_drawing = g_yellow_drawing = false;
        reentry = false;
    }
    c.r[31] = ra;
    for (int k = 0; k < 4; ++k)
        ps2::st32(game::BarUnlockedColor + 4u * k, kept[static_cast<std::size_t>(k)]), ps2::st32(game::EventPanelDefaultColor + 4u * k, kept[static_cast<std::size_t>(4 + k)]);
    if (yellow) return true;  // (yellows: no lines, the lead)
    // a blue's two lines: from its left green's right edge to its left edge, from its right edge to its right green's left
    // edge, at the leaves' height (one row: one y), in tree space through the render's matrix (x' = x m0 + y m4 + m12)
    call_int(c, game::tEventLeaf_GetBoundingBox, leaf, kBoxMin, kBoxMax);
    const float half = (ldf(kBoxMax) - ldf(kBoxMin)) * 0.5f, y = (ldf(kBoxMin + 4u) + ldf(kBoxMax + 4u)) * 0.5f;
    const float me = (ldf(kBoxMin) + ldf(kBoxMax)) * 0.5f, xl = column_x(x->left), xr = column_x(x->right);
    std::uint32_t colour;
    if (unlocked) {
        for (int k = 0; k < 4; ++k) stf(kBlueAt + 4u * k, line_colour[k]);
        colour = kBlueAt;
    } else {
        colour = call_int(c, game::tEventLeaf_IsFogOfWarred, leaf) & 0xFFu ? game::BarFoggedColor : game::BarLockedColor;
    }
    float m[16];
    for (int k = 0; k < 16; ++k) m[k] = ldf(matrix + 4u * static_cast<std::uint32_t>(k));
    const auto line = [&](float xa, float xb) {
        if (xb <= xa) return;  // (neighbours touching: no line)
        const float sx1 = xa * m[0] + y * m[4] + m[12], sx2 = xb * m[0] + y * m[4] + m[12], sy = xa * m[1] + y * m[5] + m[13];
        const ps2::Reg128 keep[2] = {c.r[4], c.r[31]};
        std::memcpy(&c.f[12], &sx1, 4), std::memcpy(&c.f[13], &sx2, 4), std::memcpy(&c.f[14], &sy, 4);
        c.r[4].sd[0] = static_cast<std::int32_t>(colour);
        {
            ps2::NoUnwind hold;
            ps2::call(c, game::RenderHLine, 32);
        }
        c.r[4] = keep[0], c.r[31] = keep[1];
    };
    if (x->left) line(xl + half, me - half);   // (H107: row 7's outer A's have one)
    if (x->right) line(me + half, xr - half);
    static int told = 0;
    if (told++ < 3) std::fprintf(stderr, "[events] event %d (blue) drawn at x %.0f (%s), its lines from %.0f and to %.0f\n", x->number, me, unlocked ? "unlocked" : "locked: vanilla", xl, xr);
    return true;
}

// (H103, the lead: at 16:9 the tree's off-centre events stretched, their numbers off their boxes) every leaf drawn as a piece of
// the tree (hud_layout tree_begin / tree_end: all its pieces one centred 4:3 picture), S1's own drawing inside it too
bool leaf_render(ps2::Cpu &c) {
    static bool busy = false;  // (the game's Render called from in here: as it is)
    if (busy || (!native::modern_mode::on() && !ps2::g_options.widescreen)) return false;
    busy = true;
    const ExtraEvent *x = native::modern_mode::on() ? extra(ps2::ld32(c.r[4].w[0] + 0x14u)) : nullptr;  // tEventLeaf::pInfo
    if (x) use_tree_of(ps2::ld32(c.r[4].w[0] + 0x14u));  // (its label: its own tree's class)
    g_render_number = x ? x->number : 0;  // (its box's number -> "S<n>": s1_set_string)
    native::hud_layout::tree_begin();
    bool done = leaf_render_s1(c);
    if (!done && (ps2::g_options.widescreen || x)) {
        const ps2::Reg128 ra = c.r[31];
        {
            ps2::NoUnwind hold;
            ps2::call(c, game::tEventLeaf_Render, 32);
        }
        c.r[31] = ra;
        done = true;
    }
    native::hud_layout::tree_end();
    g_render_number = 0;
    busy = false;
    return done;
}

bool g_loader_reentry = false;        // (the game's own LoaderEventTree running from ours)

// (H106, the lead 2026-11-16) the configurator's choices per new event: its car class, the cars it allows, its tracks with
// their weather / laps / direction. Written by scripts/event_editor.py (a web page) into event_editor/championship.txt
// (relative to tools/ps2-native-recomp: ../../event_editor; NFS_EVENTS_FILE=<file> elsewhere), read at every load of the
// Championship tree (the front end's start, back from a race). Lines:
//     event <number 33..63> class <E D2 D1 C2 C1 B A>
//     car <number> <car type>                       (up to 20 an event)
//     track <number> <track> <weather 0 clear / 1 cloud / 2 rain / 3 snow> <laps 1..15> <reverse 0 / 1>   (up to 8)
// An event the file does not name keeps the defaults (its table class, the cars / track of that class's first race).
// (The event creator, EVENT_CREATOR_PLAN.md step 2, master 2026-11-24: every EventInfo field of EVENTS.md settable; each
// line optional, an event without it keeps its donor's value:)
//     track <number> <track> <weather> <laps> <reverse> [<time of day 0..3> <traffic %> <oncoming %>]
//     kind <number> <0 race / 1 time trial / 2 lap knockout / 3 race knockout / 4 tournament / 5 point-to-point / 6 be a cop>
//     opponents <number> <count 0..7, -1 the donor's> <select 0 random / 1 the player's car / 2 the listed ones / 3 the event's cars> <catch-up, -1 the donor's>
//     opponent <number> <car type> <skill 0..9>     (up to 7; given: the listed ones, their count)
//     cops <number> <count> <strength 0..2> <roadblocks> <spikes> <smoke> <tickets> <helicopter>   (0 / 1 each)
//     beacop <number> <roadblocks> <helicopters>
//     damage <number> <0 / 1>
//     difficulty <number> <0..9>     (the opponents' skill; a listed opponent keeps its own)
//     time <number> <seconds>        (a time trial / point-to-point / be a cop: the time to beat; none: any finish within 10 minutes)
//     stages <number> <0 race / 2 lap knockout / 3 knockout> ...   (after its kind 3: the mixed knockout, each track's own type, below)
//     title <number> <text>          description <number> <text>
struct EventConfig {
    char car_class[4] = {};  // (H107: "E" .. "A", one of car_classes.hpp's)
    std::vector<int> cars;
    struct Track {
        int track, weather, laps, reverse;
        int time_of_day = -1, traffic = -1, oncoming = -1;  // (-1: the donor's)
    };
    std::vector<Track> tracks;
    int kind = -1, opponents = -1, select = -1, damage = -1;
    // (the lead 2026-12-13: "give me a opponent difficulty setting") the opponents' skill, 0..9 - the game's ten AI skill
    // levels (TheDifficultyInfo.AISkillLevel[10]; the disc's own listed opponents: 2..9, most 5..7): the skill of the
    // event's cars as opponents (select 3), and for random / the player's car opponents the race's OpponentStrength
    // (low 0..3, medium 4..6, high 7..9: Fred draws each one's skill from SkillLevelDistribution[strength][10]); -1: as before
    int difficulty = -1;
    float boost = -1.0f;
    float time = 0.0f;        // (the lead 2026-12-19) the time to beat, seconds (0: none set)
    bool mixed = false;       // (the lead 2026-12-19) "stages" given: the game's race knockout (kind 3) with a type of its own per track
    std::vector<int> stages;  // per track 0 race / 2 lap knockout / 3 knockout (a missing one: knockout)
    struct Opponent {
        int car, skill;
    };
    std::vector<Opponent> opponent_cars;
    int cops = -1, cop_strength = -1, roadblocks = -1, spikes = -1, smoke = -1, tickets = -1, helicopter = -1;
    int beacop_roadblocks = -1, beacop_choppers = -1;
    std::string title, description;
    // (the lead 2026-12-13: "add a reward section to the event editor") what passing this event unlocks: a car type or a
    // track (number, direction 0 forward / 1 backward / 2 both). mode 0: only this unlocks it ("override": the game's own
    // condition for it no longer counts), 1: either this or the game's own condition ("parallel"). rank: the finishing
    // place needed in a race / knockout / tournament (0: any pass); the timed kinds: any pass.
    struct Reward {
        bool track;
        int item, dir, mode, rank;
    };
    std::vector<Reward> rewards;
    bool exists = false;  // (an "event <n> class" line: the Custom tree's events are those)
};
// (the lead 2026-12-13: "allow me to edit the stock events as well") the game's own Championship events 1..32, by nNumber: the
// same lines of the same file. Whatever a line sets replaces the game's value; the rest stays the disc's. Its name, class,
// goals, rewards and place in the tree stay the game's. An event whose KIND changes (a line, or 2+ tracks on a race) keeps
// its progress in OUR state block, not the card's (the card lays its 256 bytes out by each event's type: EventInfo::
// GetStateSize - another type there would move every later event's progress); event 32 (the last one, whose state the
// game shares) keeps its kind.
constexpr int kStockMax = 32;
bool any_set(const EventConfig &e) {
    return !e.rewards.empty() || !e.cars.empty() || !e.tracks.empty() || !e.opponent_cars.empty() || e.kind >= 0 || e.opponents >= 0 || e.select >= 0 || e.boost >= 0.0f || e.cops >= 0 ||
           e.beacop_roadblocks >= 0 || e.damage >= 0 || e.difficulty >= 0;
}


// one file's lines into the events `get` gives by number (nullptr: not one of this file's events); the count of "event"
// lines taken. Shared by championship.txt (the 31 new events) and custom.txt (the Custom tree's, 1..31).
// (the lead 2026-11-24: "The listed ones" gave the class race's M5s, not his pool) opponents select 3: the event's own cars as
// its opponents, in turn (cars[0], cars[1], ... again), at medium skill; their count the file's, else the donor's. Made
// into a listed set (select 2) before the tables are built.
void pool_opponents(EventConfig &cf, std::uint32_t donor_count) {
    if (cf.select != 3) return;
    cf.select = 2;
    if (!cf.opponent_cars.empty() || cf.cars.empty()) return;
    const int count = cf.opponents >= 0 ? cf.opponents : static_cast<int>(std::min<std::uint32_t>(donor_count, 7u));
    for (int i = 0; i < count; ++i) cf.opponent_cars.push_back({cf.cars[static_cast<std::size_t>(i) % cf.cars.size()], cf.difficulty >= 0 ? cf.difficulty : 1});
}

// an event's "win" goal, nData: rank 1, or in the timed kinds the time to beat in the game's units (1/4000 s; EventTimeState::
// GetStatus passes a time <= it, and EventTree::SetRace gives it to the race as TimeTrialTime)
std::uint32_t goal_data(const EventConfig &cf) {
    if (cf.kind != 1 && cf.kind != 5 && cf.kind != 6) return 1u;
    return static_cast<std::uint32_t>((cf.time > 0.0f ? static_cast<double>(cf.time) : 600.0) * 4000.0 + 0.5);
}

int read_events_file(const std::string &path, const std::function<EventConfig *(int)> &get) {
    std::FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return -1;
    char line[1024];
    int events = 0;
    while (std::fgets(line, sizeof line, f)) {
        int number = 0, a = 0, b = 0, d = 0, r = 0, t = -1, tr = -1, on = -1, used = 0;
        char cls[4] = {};
        float fv = 0.0f;
        int v[7] = {};
        EventConfig *e = nullptr;
        std::string rest;
        if (std::sscanf(line, "title %d %n", &number, &used) == 1 || std::sscanf(line, "description %d %n", &number, &used) == 1) {
            if ((e = get(number))) {
                rest = line + used;
                while (!rest.empty() && (rest.back() == '\n' || rest.back() == '\r')) rest.pop_back();
                (line[0] == 't' ? e->title : e->description) = rest.substr(0, line[0] == 't' ? 40 : 360);  // (a description: the game's own longest has 358)
            }
        } else if (int got = std::sscanf(line, "reward %d car %d %d %d", &number, &a, &b, &d); got >= 2) {
            if ((e = get(number)) && a >= 0 && a < 256 && e->rewards.size() < 8) e->rewards.push_back({false, a, 0, got >= 3 && b ? 1 : 0, got >= 4 ? std::clamp(d, 0, 8) : 1});
        } else if (int got = std::sscanf(line, "reward %d track %d %d %d %d", &number, &a, &b, &d, &r); got >= 2) {
            if ((e = get(number)) && a > 0 && a < 128 && e->rewards.size() < 8)
                e->rewards.push_back({true, a, got >= 3 ? std::clamp(b, 0, 2) : 2, got >= 4 && d ? 1 : 0, got >= 5 ? std::clamp(r, 0, 8) : 1});
        } else if (std::sscanf(line, "kind %d %d", &number, &a) == 2) {
            if ((e = get(number))) e->kind = std::clamp(a, 0, 6);
        } else if (native::exact::scan(line, "time %d %f", &number, &fv) == 2) {
            if ((e = get(number))) e->time = std::clamp(fv, 0.0f, 3600.0f);
        } else if (std::sscanf(line, "stages %d %n", &number, &used) == 1 && used) {
            if ((e = get(number))) {
                e->stages.clear(), e->mixed = true, e->kind = 3;
                int step = 0;
                for (const char *q = line + used; e->stages.size() < 8 && std::sscanf(q, "%d%n", &a, &step) == 1; q += step) e->stages.push_back(a == 0 || a == 2 ? a : 3);
            }
        } else if (native::exact::scan(line, "opponents %d %d %d %f", &number, &a, &b, &fv) == 4) {
            // (count -1: the donor's; select 3 (ours): the event's own cars as the opponents; catch-up < 0: the donor's)
            if ((e = get(number))) e->opponents = a < 0 ? -1 : std::clamp(a, 0, 7), e->select = std::clamp(b, 0, 3), e->boost = fv < 0.0f ? -1.0f : std::clamp(fv, 0.0f, 4.0f);
        } else if (std::sscanf(line, "opponent %d %d %d", &number, &a, &b) == 3) {
            if ((e = get(number)) && a >= 0 && a < 256 && e->opponent_cars.size() < 7) e->opponent_cars.push_back({a, std::clamp(b, 0, 9)});  // (nSkillLevel: 0..9, the game's ten levels)
        } else if (std::sscanf(line, "cops %d %d %d %d %d %d %d %d", &number, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 8) {
            if ((e = get(number)))
                e->cops = std::clamp(v[0], 0, 8), e->cop_strength = std::clamp(v[1], 0, 2), e->roadblocks = v[2] ? 1 : 0, e->spikes = v[3] ? 1 : 0,
                e->smoke = v[4] ? 1 : 0, e->tickets = v[5] ? 1 : 0, e->helicopter = v[6] ? 1 : 0;
        } else if (std::sscanf(line, "beacop %d %d %d", &number, &a, &b) == 3) {
            if ((e = get(number))) e->beacop_roadblocks = std::clamp(a, 0, 99), e->beacop_choppers = std::clamp(b, 0, 99);
        } else if (std::sscanf(line, "difficulty %d %d", &number, &a) == 2) {
            if ((e = get(number))) e->difficulty = std::clamp(a, 0, 9);
        } else if (std::sscanf(line, "damage %d %d", &number, &a) == 2) {
            if ((e = get(number))) e->damage = a ? 1 : 0;
        } else if (std::sscanf(line, "event %d class %3s", &number, cls) == 2) {
            if ((e = get(number)) && native::car_classes::index_of(cls) >= 0) std::memcpy(e->car_class, cls, 4), e->exists = true, ++events;
        } else if (std::sscanf(line, "car %d %d", &number, &a) == 2) {
            if ((e = get(number)) && a >= 0 && a < 256 && e->cars.size() < 20) e->cars.push_back(a);
        } else if (std::sscanf(line, "track %d %d %d %d %d %d %d %d", &number, &a, &b, &d, &r, &t, &tr, &on) >= 5) {
            if ((e = get(number)) && a > 0 && a < 128 && e->tracks.size() < 8) {
                EventConfig::Track k{a, std::clamp(b, 0, 3), std::clamp(d, 1, 15), r ? 1 : 0};
                if (t >= 0) k.time_of_day = std::clamp(t, 0, 3);
                if (tr >= 0) k.traffic = std::clamp(tr, 0, 100);
                if (on >= 0) k.oncoming = std::clamp(on, 0, 100);
                e->tracks.push_back(k);
            }
        }
    }
    std::fclose(f);
    return events;
}

// (the lead 2026-12-13, rewards) the file's rewards as they sit in the loaded tree: real EventReward entries appended to the
// copy's reward table and to their event's aRewards (so the game's own "you unlocked" screen and the tree's reward marks
// show them), each remembered here for the unlock questions (unlock_all.cpp, new_cars.cpp)
struct PlacedReward {
    std::uint32_t info, n, entry;  // the EventInfo, its index in the event's list, the EventReward's address
    EventConfig::Reward r;         // (dir 0 / 1 here: "both" is two entries)
};
struct RewardCount {
    std::uint32_t info;
    std::uint8_t own, with_ours;  // nRewards as the disc has it / with the file's
};

// (2026-12-22, the lead: "lets make one for hot pursuit as well") everything above per tree: the Championship's (its file
// event_editor/championship.txt) and Hot Pursuit's (event_editor/hotpursuit.txt), the same 31 new events (events.hpp: the two
// trees have the same rows, so the same places and neighbours), the same lines; g_t: the tree being loaded / asked about
constexpr std::uint32_t kStateSize = 16u;
struct TreeEvents {
    int type;                 // EventTree::nType: 0 the Championship, 1 Hot Pursuit
    const char *name;         // its chunk's name (sub-chunk 1)
    const char *file, *env;   // the events' file (in the data folder) and the variable naming another
    const char *tag, *ext;    // its progress in the save (save_file.hpp) and beside the card
    std::uint32_t copy, room;  // our copy of the tree's chunk (the last 0x100 bytes: the Championship's room holds the texts)
    std::uint32_t state;       // the new events' states (16 bytes each), then a slot per game event 1..32 (a kind changed)
    std::uint32_t title_id, description_id;  // the new events' language ids (+ the event's index)
    EventConfig config[kExtraCount] = {};
    EventConfig stock[kStockMax + 1] = {};
    std::uint32_t extra_at = 0, stock_at = 0, stock_size = 0;  // (loader_event_tree: the new / the game's events in the copy)
    std::vector<PlacedReward> placed = {};
    std::vector<std::uint8_t> earned = {};  // (2026-12-24) placed[i] earned, as last seen with the tree loaded (file_reward without one)
    std::uint32_t tree = 0;                  // the EventTree these placed rewards' EventInfos are in (its global points at it while loaded)
    std::vector<RewardCount> reward_counts = {};
    // (2026-12-23) every EventInfo whose progress is ours, with its state (post_load): put back after the game's CalcStatePointers,
    // which the release's MemcardTester::OverwriteFred runs on both trees when a save loads (it pointed them into the card's
    // 256 bytes: the lead's R1, an S4 never raced "Failed")
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ours = {};
    bool state_ready = false;
    std::string path() const {
        const char *f = std::getenv(env);
        return f && *f ? f : native::paths::data(file);
    }
    std::uint32_t stock_state() const { return state + kStateSize * kExtraCount; }
};
constexpr std::uint32_t kStatesSize = kStateSize * (kExtraCount + kStockMax + 1);
constexpr std::uint32_t kStockText = 0x40u;  // a game event's own description id: the tree's description block + this + its number
static_assert(kStockText >= static_cast<std::uint32_t>(kExtraCount) && kStockText + kStockMax < 0x100u);
TreeEvents g_trees[2] = {
    {0, "Championship", "event_editor/championship.txt", "NFS_EVENTS_FILE", "EVNT", ".events", native::modern_memory::kNewCars + 0x74000u, 0x6000u,
     native::modern_memory::kNewCars + 0x7C000u, 0x7F0E0100u, 0x7F0E0200u},
    {1, "Hot Pursuit", "event_editor/hotpursuit.txt", "NFS_HP_EVENTS_FILE", "EVHP", ".hpevents", native::modern_memory::kHpEvents, 0x6000u,
     native::modern_memory::kHpEvents + 0x6000u, 0x7F0E0600u, 0x7F0E0700u},
};
static_assert(0x6000u + kStatesSize <= native::modern_memory::kHpEventsSize);
TreeEvents *g_t = &g_trees[0];
// the tree an EventInfo is in (not the Custom tree's: custom_index first); nullptr: none
TreeEvents *tree_events(std::uint32_t info) {
    const std::uint32_t tree = info ? ps2::ld32(info) : 0;  // EventInfo::pTree
    const std::uint32_t type = tree ? ps2::ld32(tree + 0x8u) : 9u;
    return type <= 1u ? &g_trees[type] : nullptr;
}
void use_tree_of(std::uint32_t info) {
    if (custom_index(info) < 0)
        if (TreeEvents *t = tree_events(info)) g_t = t;
}
// an event's rewards as entries: both directions two; no more than fit beside the event's own (8 in all)
std::vector<EventConfig::Reward> reward_entries(const EventConfig &cf, std::uint32_t own) {
    std::vector<EventConfig::Reward> out;
    for (const EventConfig::Reward &r : cf.rewards)
        for (int dir = r.track && r.dir == 2 ? 0 : r.dir; dir <= (r.track && r.dir == 2 ? 1 : r.dir); ++dir)
            if (own + out.size() < 8u) out.push_back({r.track, r.item, r.track ? dir : 0, r.mode, r.rank});
    return out;
}

void load_config() {
    for (EventConfig &e : g_t->config) e = EventConfig{};
    for (EventConfig &e : g_t->stock) e = EventConfig{};
    const int events = read_events_file(g_t->path(), [](int n) { return extra_event(n) ? &g_t->config[n - kFirstExtra] : n >= 1 && n <= kStockMax ? &g_t->stock[n] : nullptr; });
    static int told = 0;
    if (events >= 0 && told++ < 6) std::fprintf(stderr, "[events] the configurator's file %s: %d events set\n", g_t->path().c_str(), events);
}

// (H106, the lead: the new events' progress in a file of our own) every new event's state (16 bytes each: a tournament's
// size, the largest type) in our memory, not in the card's Fred.ChampionshipState (whose 256 bytes had 13 left): loaded from
// <card>.events at the tree's load, written back there when it changes (save_states, from get_status).
// (TreeEvents::state: the Championship's at kNewCars + 0x7C000; after the new events' 31 (2026-12-13) a slot per game event
// 1..32 (by number), used only by one whose kind was changed)
constexpr std::uint32_t kState = native::modern_memory::kNewCars + 0x7C000u;
static_assert(kState + kStatesSize <= native::modern_memory::kNewCars + native::modern_memory::kNewCarsSize);

// our states to / from the guest's memory (n bytes; a shorter part of a save: an older roster of events, the rest untried)
void put_states(std::uint32_t at, std::uint32_t n, const std::optional<native::save_file::Bytes> &b) {
    for (std::uint32_t i = 0; i < n; ++i) ps2::st8(at + i, b && i < b->size() ? (*b)[i] : std::uint8_t{0});
}
native::save_file::Bytes take_states(std::uint32_t at, std::uint32_t n) {
    native::save_file::Bytes b(n);
    for (std::uint32_t i = 0; i < n; ++i) b[i] = ps2::ld8(at + i);
    return b;
}
void load_states(TreeEvents &t) {
    put_states(t.state, kStatesSize, native::save_file::saved(t.tag, t.ext));
    t.state_ready = true;
}
// (H161) kept when the game saves (save_file.hpp); each tree's
const bool g_states_saved = native::save_file::feature("EVNT", []() -> std::optional<native::save_file::Bytes> {
    if (!g_trees[0].state_ready) return std::nullopt;
    return take_states(g_trees[0].state, kStatesSize);
}, [] { if (g_trees[0].state_ready) load_states(g_trees[0]); });
const bool g_hp_states_saved = native::save_file::feature("EVHP", []() -> std::optional<native::save_file::Bytes> {
    if (!g_trees[1].state_ready) return std::nullopt;
    return take_states(g_trees[1].state, kStatesSize);
}, [] { if (g_trees[1].state_ready) load_states(g_trees[1]); });

}  // namespace

const char *event_class(int number) {
    const ExtraEvent *x = extra_event(number);
    if (!x) return nullptr;
    const char *c = g_t->config[number - kFirstExtra].car_class;
    return c[0] ? c : x->car_class;
}

namespace {

// (M-102 / H102, the lead 2026-11-16) a custom event "S1" in the Championship tree: LoaderEventTree(bChunk *) gets, for the
// "Championship" chunk (FRONTEND\FRONTB.BUN, 0x80034A00: sub-chunks 0x1 name, 0x34A01 cars (EventCar 4 bytes), 0x34A02
// tracks (EventTrack 4), 0x34A03 goals (EventGoal 8), 0x34A04 rewards, 0x34A05 events (EventInfo 0xBC), 0x34A06 opponents;
// the tree's arrays point into it), a copy in our memory with more goals / events (and H106 cars / tracks), and the game's
// own loader runs on that copy.
//  - per new event (kExtraEvents, number order) a goal (nType 1 rank, nEvent its number, nData 1) "win", appended (the
//    others keep their indices), and an event: a copy of the game's first plain race of its class (nClass 1..5 = A..E:
//    E event 1, D 7, C 16, B 21, A 29: its cars, track and opponents), nNumber its number, sName its label, no goals (no
//    parent, no line from above: the lead), no rewards, its own title / description ids (kTitleText / kDescriptionText +
//    its index); appended last (the game's events keep their card offsets).
//  - (H106) the configurator's cars / tracks appended to the copy's car / track tables, the event pointed at them: EventCar
//    {no goal, the car, skin 0} as the game's own; EventTrack = the class race's first track (its traffic, time of day)
//    with the chosen track, weather, laps, direction. Laid out by the game's loader as 1-byte races; then (post_load) an
//    event with 2+ tracks becomes a tournament (nType 4: the game's own multi-race type, objective "win" as its own), and
//    every new event's state is ours (kState: pState, 16 bytes each), not the card's.
// Their placement, lines and colours: the master's code.
// Unloading: UnloaderEventTree only checks the chunk's ID and frees every tree: the copy is not referenced after.
constexpr std::uint32_t kRewards = 0x34A04u;
constexpr std::uint32_t kTreeChunk = 0x80034A00u, kCars = 0x34A01u, kTracks = 0x34A02u, kGoals = 0x34A03u, kEvents = 0x34A05u, kOpponents = 0x34A06u, kInfoSize = 0xBCu;
constexpr std::uint32_t kCopy = native::modern_memory::kNewCars + 0x74000u, kCopyRoom = 0x6000u;  // (the Championship's; new_cars.cpp's room ends at +0x73000)
static_assert(kCopy + kCopyRoom <= kState);
constexpr std::uint32_t kEventNumberText = 0x111AFu;  // the game's "Event %d" (tEventBlurb::RedrawActiveEvent)
constexpr std::uint32_t kText = kCopy + kCopyRoom - 0x100u;  // the texts' strings (the last 256 bytes of the room)

// a sub-chunk of the tree chunk: its data and size (0: none)
struct Sub {
    std::uint32_t data = 0, size = 0;
};

// after the game's loader: the tournaments and our states (the copy's events at g_t->extra_at)
void post_load() {
    // (once: after that they are in our memory, and a save being loaded puts its own there. Read again at every load of the menus, an
    // event's progress since the last save was lost with Autosave off: 2026-12-19)
    if (!g_t->state_ready) load_states(*g_t);
    if (std::getenv("NFS_EVENTS_STATE_LOG")) std::fprintf(stderr, "[events] post_load %s: new events at 0x%08X, their states at 0x%08X\n", g_t->name, g_t->extra_at, g_t->state);
    int tournaments = 0;
    g_t->ours.clear();
    for (int k = 0; k < kExtraCount; ++k) {
        const std::uint32_t e = g_t->extra_at + kInfoSize * static_cast<std::uint32_t>(k);
        if (ps2::ld8(e + 0x3Cu) > 1 && g_t->config[k].kind < 0) ps2::st8(e + 0x29u, 4), ++tournaments;  // nTracks > 1: a tournament (nType 4), unless a kind is set
        ps2::st32(e + 4u, g_t->state + kStateSize * static_cast<std::uint32_t>(k));  // pState: ours
        g_t->ours.push_back({e, ps2::ld32(e + 4u)});
    }
    // (2026-12-13) the game's own events the file changes the kind of (g_t->stock): now, after the game's loader laid the card's
    // state out by their own types; such an event's progress is ours
    int stock = 0, moved = 0;
    for (std::uint32_t e = g_t->stock_at; e + kInfoSize <= g_t->stock_at + g_t->stock_size; e += kInfoSize) {
        const int n = static_cast<std::int8_t>(ps2::ld8(e + 0x28u));
        if (n < 1 || n > kStockMax || !any_set(g_t->stock[n])) continue;
        ++stock;
        // (2026-12-24, the lead: the game's own events rebalanced, their texts fixed to the new cars) a description from the file:
        // its own language id (the tree's description block + 0x40 + its number), answered by text()
        if (!g_t->stock[n].description.empty()) ps2::st32(e + 0xB4u, g_t->description_id + kStockText + static_cast<std::uint32_t>(n));
        const int own = ps2::ld8(e + 0x29u);
        const int want = g_t->stock[n].kind >= 0 ? g_t->stock[n].kind : own == 0 && ps2::ld8(e + 0x3Cu) > 1 ? 4 : own;
        if (want == own || n == kStockMax) continue;
        ps2::st8(e + 0x29u, static_cast<std::uint8_t>(want));
        ps2::st32(e + 4u, g_t->stock_state() + kStateSize * static_cast<std::uint32_t>(n));
        g_t->ours.push_back({e, ps2::ld32(e + 4u)});
        ++moved;
    }
    // (rewards) each one's test by its event's kind as it now is (EventInfo::IsRewardUnlocked: rank <= nTest in a race /
    // knockout / tournament, time <= nTest in the timed kinds): the place needed, or anything that passes
    for (const PlacedReward &p : g_t->placed) {
        const int kind = ps2::ld8(p.info + 0x29u);
        const bool ranked = kind == 0 || kind == 2 || kind == 3 || kind == 4;
        ps2::st32(p.entry + 4u, ranked ? static_cast<std::uint32_t>(p.r.rank > 0 ? p.r.rank : 99) : 0x7FFFFFFFu);
        static int said = 0;
        if (said++ < 16)
            std::fprintf(stderr, "[events] reward: event %d unlocks %s %d%s (%s; needs %s %d)\n", static_cast<std::int8_t>(ps2::ld8(p.info + 0x28u)), p.r.track ? "track" : "car", p.r.item,
                         p.r.track ? (p.r.dir ? " backward" : " forward") : "", p.r.mode ? "or the game's own condition" : "this alone", ranked ? "place" : "a pass, kind", ranked ? (p.r.rank > 0 ? p.r.rank : 99) : kind);
    }
    static int told = 0;
    if (told++ < 3)
        std::fprintf(stderr, "[events] the new events' progress from %s (%d tournaments); %d of the game's own events changed by the file (%d with another kind: their progress ours)\n",
                     "the save", tournaments, stock, moved);
    // (the creator) each event the file sets more than cars / tracks for, as the game now holds it (EVENTS.md section 2)
    for (int k = 0; k < kExtraCount && told <= 3; ++k) {
        const EventConfig &cf = g_t->config[k];
        if (cf.kind < 0 && cf.opponents < 0 && cf.opponent_cars.empty() && cf.cops < 0 && cf.damage < 0 && cf.title.empty() && cf.beacop_roadblocks < 0) continue;
        const std::uint32_t e = g_t->extra_at + kInfoSize * static_cast<std::uint32_t>(k);
        std::fprintf(stderr, "[events] event %d as loaded: kind %u, opponents %u (select %u, catch-up %.2f), cops %u (strength %u, roadblocks %u spikes %u smoke %u tickets %u helicopter %u), be a cop %u / %u, damage %u, tracks %u\n",
                     kFirstExtra + k, ps2::ld8(e + 0x29u), ps2::ld8(e + 0x3Fu), ps2::ld8(e + 0x2Bu), ldf(e + 0xACu), ps2::ld8(e + 0x2Cu), ps2::ld32(e + 0x30u), ps2::ld8(e + 0x34u),
                     ps2::ld8(e + 0x35u), ps2::ld8(e + 0x36u), ps2::ld8(e + 0x37u), ps2::ld8(e + 0x38u), ps2::ld8(e + 0x39u), ps2::ld8(e + 0x3Au), ps2::ld32(e + 0xB8u), ps2::ld8(e + 0x3Cu));
    }
}


// ---------------------------------------------------------------------------------------------------------------------
// The Custom tree (EVENTS.md section 5, the lead 2026-11-24: standalone events, "Both"): event_editor/custom.txt (the same
// lines as championship.txt, events 1..31 that have an "event <n> class" line; NFS_CUSTOM_EVENTS=<file> elsewhere) built
// into a tree of its own after the Championship's load: a 0x80034A00 chunk named "Championship" (EventTree::SetName takes
// no other name: the loader would drop it), its tables holding only its events' cars / tracks / opponents and one "win"
// goal each, each event a copy of the Championship's first race of its class (its donor) with the file's settings; the
// game's own LoaderEventTree makes the tree; then pUltimateTree is put back to the real Championship, ours renamed "Custom"
// in its own malloc'd name buffer, its events' states ours (<card>.custom). FrontendDatabase::GetEventTree answers it
// while the main menu's CUSTOM EVENTS is open (track_editor_menu.cpp sets it, the main menu's next highlight clears it).
constexpr int kCustomMax = 31;  // (never number 32: CalcStatePointers gives event 32 Fred.pUltimateState)
constexpr std::uint32_t kCustomCopy = native::modern_memory::kNewCars + 0x7C400u, kCustomRoom = 0x3400u;
constexpr std::uint32_t kCustomState = kCustomCopy + kCustomRoom;  // 16 bytes an event
static_assert(kState + kStateSize * kExtraCount <= kCustomCopy);
static_assert(kCustomState + kStateSize * kCustomMax <= native::modern_memory::kNewCars + native::modern_memory::kNewCarsSize);
constexpr std::uint32_t kCustomTitle = 0x7F0E0400u, kCustomDescription = 0x7F0E0500u;  // + the event's index
EventConfig g_custom[kCustomMax];
std::uint32_t g_custom_tree = 0;  // the loaded Custom tree (EventTree*), 0: none
bool g_custom_on = false;         // the main menu's CUSTOM EVENTS picked: GetEventTree answers ours
std::uint32_t g_custom_selected = 0;  // the Championship's SelectedChallengeEvent, kept while the Custom tree is open
bool g_custom_selected_kept = false;
bool g_custom_pending = false;  // CUSTOM EVENTS picked: World Racing's menu passes it on to its Championship
bool g_custom_states_ready = false;
void load_custom_states() {
    g_custom_states_ready = true;
    std::optional<native::save_file::Bytes> b = native::save_file::saved("CUST", ".custom");
    if (b && b->size() >= 4 && std::memcmp(b->data(), "rim ", 4) == 0) b.reset();  // (an old .custom can be the rims' lines instead: both wrote that file)
    put_states(kCustomState, kStateSize * kCustomMax, b);
}
// (H161) kept when the game saves
const bool g_custom_states_saved = native::save_file::feature("CUST", []() -> std::optional<native::save_file::Bytes> {
    if (!g_custom_tree) return std::nullopt;
    return take_states(kCustomState, kStateSize * kCustomMax);
}, [] { if (g_custom_tree) load_custom_states(); });

std::string custom_path() {
    const char *f = std::getenv("NFS_CUSTOM_EVENTS");
    return f && *f ? f : native::paths::data("event_editor/custom.txt");
}
// the custom event an EventInfo is (its index in the tree), -1: not one
int custom_index(std::uint32_t info) {
    if (!g_custom_tree || !info || ps2::ld32(info) != g_custom_tree) return -1;
    const std::uint32_t first = ps2::ld32(g_custom_tree + 0x3Cu), n = ps2::ld32(g_custom_tree + 0x44u);  // pEvents, nEvents
    if (info < first || info >= first + kInfoSize * n) return -1;
    return static_cast<int>((info - first) / kInfoSize);
}

void build_custom(ps2::Cpu &c, Sub cars, Sub tracks, Sub events, Sub opponents) {
    g_custom_tree = 0;
    for (EventConfig &e : g_custom) e = EventConfig{};
    const int found = read_events_file(custom_path(), [](int n) { return n >= 1 && n <= kCustomMax ? &g_custom[n - 1] : nullptr; });
    std::vector<int> numbers;
    for (int n = 1; n <= kCustomMax; ++n)
        if (g_custom[n - 1].exists) numbers.push_back(n);
    if (numbers.empty()) {
        static int told = 0;
        if (found >= 0 && told++ < 2) std::fprintf(stderr, "[events] the Custom tree: no events in %s\n", custom_path().c_str());
        return;
    }
    // the tables: per event its cars / tracks / opponents (the file's, else its donor's), one goal
    std::vector<std::uint32_t> car_t, track_t, opp_t;
    struct Built {
        int number;
        std::uint32_t donor, car0, ncar, track0, ntrack, opp0, nopp;
    };
    std::vector<Built> built;
    const std::uint32_t track_base_n = tracks.size / 4u;
    for (const int n : numbers) {
        EventConfig &cf = g_custom[n - 1];
        const int wanted = native::car_classes::game_class(cf.car_class);
        std::uint32_t donor = events.data;
        for (std::uint32_t d = events.data; d + kInfoSize <= events.data + events.size; d += kInfoSize)
            if (ps2::ld8(d + 0x29u) == 0 && ps2::ld8(d + 0x2Au) == wanted && ps2::ld8(d + 0x28u) < 31) {
                donor = d;
                break;
            }
        pool_opponents(cf, ps2::ld8(donor + 0x3Fu));
        Built b{n, donor, static_cast<std::uint32_t>(car_t.size()), 0, static_cast<std::uint32_t>(track_t.size()), 0, static_cast<std::uint32_t>(opp_t.size()), 0};
        if (!cf.cars.empty())
            for (const int car : cf.cars) car_t.push_back(0xFFFFu | static_cast<std::uint32_t>(car) << 16);
        else
            for (std::uint32_t i = 0; i < ps2::ld8(donor + 0x3Bu) && i < 20u; ++i) car_t.push_back(ps2::ld32(cars.data + 4u * ps2::ld16(donor + 0x44u + 2u * i)));
        b.ncar = static_cast<std::uint32_t>(car_t.size()) - b.car0;
        const std::uint32_t t0 = ps2::ld16(donor + 0x6Cu);
        const std::uint32_t base = t0 < track_base_n ? ps2::ld32(tracks.data + 4u * t0) : 0x00C8C000u;
        if (!cf.tracks.empty())
            for (const EventConfig::Track &t : cf.tracks) {
                std::uint32_t v = base & ~0x3FFFFu;
                v |= static_cast<std::uint32_t>(t.track) & 0xFFu;
                v |= static_cast<std::uint32_t>(t.reverse) << 9;
                v |= static_cast<std::uint32_t>(t.weather) << 10;
                v = t.time_of_day >= 0 ? (v & ~0x3000u) | static_cast<std::uint32_t>(t.time_of_day) << 12 : v | (base & 0x3000u);
                v |= static_cast<std::uint32_t>(t.laps) << 14;
                if (t.traffic >= 0) v = (v & ~(0x7Fu << 18)) | static_cast<std::uint32_t>(t.traffic) << 18;
                if (t.oncoming >= 0) v = (v & ~(0x7Fu << 25)) | static_cast<std::uint32_t>(t.oncoming) << 25;
                track_t.push_back(v);
            }
        else
            for (std::uint32_t i = 0; i < ps2::ld8(donor + 0x3Cu) && i < 8u; ++i) track_t.push_back(ps2::ld32(tracks.data + 4u * ps2::ld16(donor + 0x6Cu + 2u * i)));
        b.ntrack = static_cast<std::uint32_t>(track_t.size()) - b.track0;
        if (!cf.opponent_cars.empty())
            for (const EventConfig::Opponent &o : cf.opponent_cars) opp_t.push_back(static_cast<std::uint32_t>(o.car) | static_cast<std::uint32_t>(o.skill) << 16);
        else if (opponents.data)
            for (std::uint32_t i = 0; i < ps2::ld8(donor + 0x3Fu) && i < 7u; ++i) opp_t.push_back(ps2::ld32(opponents.data + 4u * ps2::ld16(donor + 0x9Cu + 2u * i)));
        b.nopp = static_cast<std::uint32_t>(opp_t.size()) - b.opp0;
        built.push_back(b);
    }
    const std::uint32_t ne = static_cast<std::uint32_t>(built.size());
    const std::uint32_t need = 8u + (8u + 16u) + (8u + 4u * car_t.size()) + (8u + 4u * track_t.size()) + (8u + 8u * ne) + 8u + (8u + kInfoSize * ne) + (8u + 4u * opp_t.size());
    if (need > kCustomRoom) {
        std::fprintf(stderr, "[events] the Custom tree: %u bytes needed, %u room: not built\n", need, kCustomRoom);
        return;
    }
    std::uint32_t w = kCustomCopy + 8u;
    const auto sub = [&](std::uint32_t id, std::uint32_t size) { ps2::st32(w, id), ps2::st32(w + 4u, size); w += 8u; return w; };
    const char kName[16] = "Championship";
    std::uint32_t at = sub(1u, 16u);
    for (std::uint32_t i = 0; i < 16u; ++i) ps2::st8(at + i, static_cast<std::uint8_t>(kName[i]));
    w += 16u;
    const auto table = [&](std::uint32_t id, const std::vector<std::uint32_t> &v) {
        const std::uint32_t a = sub(id, 4u * static_cast<std::uint32_t>(v.size()));
        for (std::size_t i = 0; i < v.size(); ++i) ps2::st32(a + 4u * static_cast<std::uint32_t>(i), v[i]);
        w += 4u * static_cast<std::uint32_t>(v.size());
    };
    table(kCars, car_t);
    table(kTracks, track_t);
    at = sub(kGoals, 8u * ne);
    for (std::uint32_t k = 0; k < ne; ++k)  // "win": rank 1 in event n
        ps2::st16(at + 8u * k, 1), ps2::st16(at + 8u * k + 2u, static_cast<std::uint16_t>(built[k].number)), ps2::st32(at + 8u * k + 4u, goal_data(g_custom[built[k].number - 1]));
    w += 8u * ne;
    sub(0x34A04u, 0u);  // no rewards
    at = sub(kEvents, kInfoSize * ne);
    for (std::uint32_t k = 0; k < ne; ++k) {
        const Built &b = built[k];
        const EventConfig &cf = g_custom[b.number - 1];
        const std::uint32_t e = at + kInfoSize * k;
        for (std::uint32_t i = 0; i < kInfoSize; i += 4u) ps2::st32(e + i, ps2::ld32(b.donor + i));
        char name[32] = {};
        std::snprintf(name, sizeof name, "%s", cf.title.empty() ? ("Custom " + std::to_string(b.number)).c_str() : cf.title.c_str());
        for (std::uint32_t i = 0; i < 32u; ++i) ps2::st8(e + 8u + i, static_cast<std::uint8_t>(name[i]));
        ps2::st8(e + 0x28u, static_cast<std::uint8_t>(b.number));
        ps2::st8(e + 0x29u, static_cast<std::uint8_t>(cf.kind >= 0 ? cf.kind : b.ntrack > 1 ? 4 : 0));
        ps2::st8(e + 0x2Au, static_cast<std::uint8_t>(native::car_classes::game_class(cf.car_class)));
        ps2::st8(e + 0x3Bu, static_cast<std::uint8_t>(b.ncar)), ps2::st8(e + 0x3Cu, static_cast<std::uint8_t>(b.ntrack));
        ps2::st8(e + 0x3Du, 0), ps2::st8(e + 0x3Eu, 0), ps2::st8(e + 0x3Fu, static_cast<std::uint8_t>(b.nopp));  // goals, rewards, opponents
        for (std::uint32_t i = 0; i < 20u; ++i) ps2::st16(e + 0x44u + 2u * i, i < b.ncar ? static_cast<std::uint16_t>(b.car0 + i) : 0);
        for (std::uint32_t i = 0; i < 8u; ++i) ps2::st16(e + 0x6Cu + 2u * i, i < b.ntrack ? static_cast<std::uint16_t>(b.track0 + i) : 0);
        for (std::uint32_t i = 0; i < 8u; ++i) ps2::st16(e + 0x7Cu + 2u * i, 0), ps2::st16(e + 0x8Cu + 2u * i, 0);
        for (std::uint32_t i = 0; i < 7u; ++i) ps2::st16(e + 0x9Cu + 2u * i, i < b.nopp ? static_cast<std::uint16_t>(b.opp0 + i) : 0);
        ps2::st16(e + 0x42u, static_cast<std::uint16_t>(k));  // nObjective: its "win"
        ps2::st32(e + 0xB0u, kCustomTitle + k), ps2::st32(e + 0xB4u, kCustomDescription + k);
        if (!cf.opponent_cars.empty()) ps2::st8(e + 0x2Bu, 2);
        else {
            if (cf.opponents >= 0) ps2::st8(e + 0x3Fu, static_cast<std::uint8_t>(std::min<std::uint32_t>(static_cast<std::uint32_t>(cf.opponents), cf.select == 2 ? b.nopp : 7u)));
            if (cf.select >= 0) ps2::st8(e + 0x2Bu, static_cast<std::uint8_t>(cf.select));
        }
        if (cf.boost >= 0.0f) stf(e + 0xACu, cf.boost);
        if (cf.cops >= 0) {
            ps2::st8(e + 0x2Cu, static_cast<std::uint8_t>(cf.cops)), ps2::st32(e + 0x30u, static_cast<std::uint32_t>(cf.cop_strength));
            ps2::st8(e + 0x34u, static_cast<std::uint8_t>(cf.roadblocks)), ps2::st8(e + 0x35u, static_cast<std::uint8_t>(cf.spikes));
            ps2::st8(e + 0x36u, static_cast<std::uint8_t>(cf.smoke)), ps2::st8(e + 0x37u, static_cast<std::uint8_t>(cf.tickets));
            ps2::st8(e + 0x38u, static_cast<std::uint8_t>(cf.helicopter));
        }
        if (cf.beacop_roadblocks >= 0) ps2::st8(e + 0x39u, static_cast<std::uint8_t>(cf.beacop_roadblocks)), ps2::st8(e + 0x3Au, static_cast<std::uint8_t>(cf.beacop_choppers));
        if (cf.damage >= 0) ps2::st32(e + 0xB8u, static_cast<std::uint32_t>(cf.damage));
    }
    w += kInfoSize * ne;
    table(kOpponents, opp_t);
    ps2::st32(kCustomCopy, kTreeChunk), ps2::st32(kCustomCopy + 4u, w - kCustomCopy - 8u);
    // the game's loader makes the tree (it takes it as the Championship: pUltimateTree put back after)
    const std::uint32_t real = ps2::ld32(game::pUltimateTree);
    const ps2::Reg128 ra = c.r[31], a0 = c.r[4];
    c.r[4].sd[0] = static_cast<std::int32_t>(kCustomCopy);
    {
        ps2::NoUnwind hold;
        g_loader_reentry = true;
        ps2::call(c, game::LoaderEventTree, 32);
        g_loader_reentry = false;
    }
    c.r[31] = ra, c.r[4] = a0;
    const std::uint32_t tree = ps2::ld32(game::pUltimateTree);
    ps2::st32(game::pUltimateTree, real);
    if (!tree || tree == real) {
        std::fprintf(stderr, "[events] the Custom tree: the game's loader made no tree\n");
        return;
    }
    if (const std::uint32_t name = ps2::ld32(tree + 0x0Cu)) {  // pName: "Custom" in its own buffer ("Championship" fits it)
        const char kCustom[] = "Custom";
        for (std::uint32_t i = 0; i < sizeof kCustom; ++i) ps2::st8(name + i, static_cast<std::uint8_t>(kCustom[i]));
    }
    if (!g_custom_states_ready) load_custom_states();  // (its progress: ours; once, as the new events')
    const std::uint32_t first = ps2::ld32(tree + 0x3Cu), n = ps2::ld32(tree + 0x44u);
    for (std::uint32_t k = 0; k < n && k < static_cast<std::uint32_t>(kCustomMax); ++k) ps2::st32(first + kInfoSize * k + 4u, kCustomState + kStateSize * k);
    g_custom_tree = tree;
    std::fprintf(stderr, "[events] the Custom tree: %u events from %s (tree 0x%08X, %u bytes; %zu cars, %zu tracks, %zu opponents)\n", n,
                 custom_path().c_str(), tree, w - kCustomCopy, car_t.size(), track_t.size(), opp_t.size());
}

// FrontendDatabase::GetEventTree(this): the Custom tree while CUSTOM EVENTS is open and the game is World Racing's
bool get_event_tree(ps2::Cpu &c) {
    if (!native::modern_mode::on() || !g_custom_on || !g_custom_tree) return false;
    if (ps2::ld32(c.r[4].w[0] + 0x1072Cu) != 8u) return false;  // Fred.GameType: FRED_ULTIMATE_GAME
    c.r[2].sd[0] = static_cast<std::int32_t>(g_custom_tree);
    static int told = 0;
    if (told++ < 5) std::fprintf(stderr, "[events] GetEventTree: the Custom tree 0x%08X\n", g_custom_tree);
    return true;
}

bool loader_event_tree(ps2::Cpu &c) {
    bool &reentry = g_loader_reentry;  // (the game's own loader, called from here and from build_custom)
    if (reentry || !native::modern_mode::on()) return false;
    const std::uint32_t chunk = c.r[4].w[0];
    if (!chunk || ps2::ld32(chunk) != kTreeChunk) return false;
    if (std::getenv("NFS_EVENTS_STATE_LOG")) std::fprintf(stderr, "[events] LoaderEventTree(0x%08X)\n", chunk);
    const std::uint32_t size = ps2::ld32(chunk + 4u), first = chunk + 8u, end = first + size;
    // its name (sub-chunk 1): the Championship tree or (2026-12-22) Hot Pursuit's; its sub-chunks
    TreeEvents *which = nullptr;
    Sub cars, tracks, events, opponents, rewards;
    for (std::uint32_t at = first; at + 8u <= end; at += 8u + ps2::ld32(at + 4u)) {
        const std::uint32_t id = ps2::ld32(at), n = ps2::ld32(at + 4u);
        if (id == kRewards) rewards = {at + 8u, n};
        if (id == 1u) {
            char name[16] = {};
            for (std::uint32_t i = 0; i < 15; ++i) name[i] = static_cast<char>(ps2::ld8(at + 8u + i));
            for (TreeEvents &t : g_trees)
                if (std::strcmp(name, t.name) == 0) which = &t;
        }
        if (id == kCars) cars = {at + 8u, n};
        if (id == kTracks) tracks = {at + 8u, n};
        if (id == kEvents) events = {at + 8u, n};
        if (id == kOpponents) opponents = {at + 8u, n};
    }
    if (!which || events.size < kInfoSize || !cars.data || !tracks.data) return false;
    g_t = which;
    const bool championship = which->type == 0;
    load_config();
    const std::uint32_t n_extra = static_cast<std::uint32_t>(kExtraCount);
    // each new event's class race (its donor) and its added cars / tracks
    std::uint32_t donor[kExtraCount] = {}, add_cars = 0, add_tracks = 0, add_opponents = 0;
    for (std::uint32_t k = 0; k < n_extra; ++k) {
        const int wanted = native::car_classes::game_class(event_class(kExtraEvents[k].number));  // (H107: D2 / D1 -> D ...)
        donor[k] = 0;
        for (std::uint32_t d = events.data; d + kInfoSize <= events.data + events.size; d += kInfoSize)
            if (ps2::ld8(d + 0x29u) == 0 && ps2::ld8(d + 0x2Au) == wanted && ps2::ld8(d + 0x28u) < 31) {
                donor[k] = d;
                break;
            }
        // (2026-12-22) Hot Pursuit has no plain race of class C (3): its first event of the class with opponents (a knockout, a
        // tournament: made one race on its first track below), else the tree's first race of any class (the Championship
        // has a race of every class: unchanged)
        for (std::uint32_t d = events.data; !donor[k] && d + kInfoSize <= events.data + events.size; d += kInfoSize)
            if (const std::uint8_t type = ps2::ld8(d + 0x29u); (type == 2 || type == 3 || type == 4) && ps2::ld8(d + 0x2Au) == wanted && ps2::ld8(d + 0x3Fu) > 0) donor[k] = d;
        for (std::uint32_t d = events.data; !donor[k] && d + kInfoSize <= events.data + events.size; d += kInfoSize)
            if (ps2::ld8(d + 0x29u) == 0 && ps2::ld8(d + 0x28u) < 31) donor[k] = d;
        if (!donor[k]) donor[k] = events.data;
        add_cars += static_cast<std::uint32_t>(g_t->config[k].cars.size()), add_tracks += static_cast<std::uint32_t>(g_t->config[k].tracks.size());
        pool_opponents(g_t->config[k], ps2::ld8(donor[k] + 0x3Fu));
        add_opponents += opponents.data ? static_cast<std::uint32_t>(g_t->config[k].opponent_cars.size()) : 0u;
    }
    // (2026-12-13) the game's own events the file changes: each one's EventInfo on the disc, its cars / tracks / opponents
    std::uint32_t stock_at[kStockMax + 1] = {};
    for (std::uint32_t d = events.data; d + kInfoSize <= events.data + events.size; d += kInfoSize)
        if (const int n = static_cast<std::int8_t>(ps2::ld8(d + 0x28u)); n >= 1 && n <= kStockMax && !stock_at[n]) stock_at[n] = d;
    for (int n = 1; n <= kStockMax; ++n) {
        if (!stock_at[n]) g_t->stock[n] = EventConfig{};
        pool_opponents(g_t->stock[n], stock_at[n] ? ps2::ld8(stock_at[n] + 0x3Fu) : 0u);
        add_cars += static_cast<std::uint32_t>(g_t->stock[n].cars.size()), add_tracks += static_cast<std::uint32_t>(g_t->stock[n].tracks.size());
        add_opponents += opponents.data ? static_cast<std::uint32_t>(g_t->stock[n].opponent_cars.size()) : 0u;
    }
    // (rewards) the file's reward entries: the new events' (none of their own), then the game's events' (after their own)
    std::uint32_t add_rewards = 0;
    g_t->placed.clear(), g_t->reward_counts.clear();
    for (std::uint32_t k = 0; k < n_extra; ++k) add_rewards += rewards.data ? static_cast<std::uint32_t>(reward_entries(g_t->config[k], 0).size()) : 0u;
    for (int n = 1; n <= kStockMax; ++n)
        add_rewards += rewards.data && stock_at[n] ? static_cast<std::uint32_t>(reward_entries(g_t->stock[n], ps2::ld8(stock_at[n] + 0x3Eu)).size()) : 0u;
    // (H107, the lead 2026-11-17) the game's events whose car list is a whole class get that class's NEW pool (every car of the
    // 7-class roster: car_classes.hpp, from the loaded car table; the game's own "...HP" editions left out as its pools do):
    // event 1 (all of E) -> E, 10 / 14 (all of D) -> D1, 26 (all of B) -> B; every other event keeps its own (special pools)
    struct VanillaPool {
        int event;
        const char *cls;
        std::vector<int> cars;
    };
    VanillaPool pools[] = {{1, "E", {}}, {10, "D1", {}}, {14, "D1", {}}, {26, "B", {}}};
    if (const std::uint32_t array = championship ? ps2::ld32(game::CarTypeInfoArray) : 0u)  // (the Championship's events only)
        for (int type = 0; type < 192; ++type) {
            char name[33] = {};
            for (std::uint32_t i = 0; i < 32; ++i) name[i] = static_cast<char>(ps2::ld8(array + static_cast<std::uint32_t>(type) * 0x560u + i));
            if (!name[0]) break;
            const std::size_t len = std::strlen(name);
            if (type < 64 && len > 2 && std::strcmp(name + len - 2, "HP") == 0) continue;
            const char *cls = native::car_classes::of(type, name);
            for (VanillaPool &v : pools)
                if (cls && std::strcmp(cls, v.cls) == 0 && v.cars.size() < 20) v.cars.push_back(type);
        }
    for (const VanillaPool &v : pools) add_cars += static_cast<std::uint32_t>(v.cars.size());
    if (size + 8u + (8u + kInfoSize) * n_extra + 4u * (add_cars + add_tracks + add_opponents) + 8u * add_rewards > g_t->room - 0x100u) return false;
    const std::uint32_t car_base = cars.size / 4u, track_base = tracks.size / 4u, opponent_base = opponents.size / 4u, reward_base = rewards.size / 8u;
    std::uint32_t rewards_out = 0;  // (the copy's reward table)
    // copy, growing the cars, tracks, goals and events
    const std::uint32_t copy = g_t->copy;
    std::uint32_t out = copy + 8u, goal_index = 0, cars_out = 0, tracks_out = 0;  // (the copy's car / track tables: the log below)
    for (std::uint32_t at = first; at + 8u <= end;) {
        const std::uint32_t id = ps2::ld32(at), n = ps2::ld32(at + 4u), data = at + 8u;
        const std::uint32_t add = id == kGoals ? 8u * n_extra : id == kEvents ? kInfoSize * n_extra : id == kCars ? 4u * add_cars : id == kTracks ? 4u * add_tracks
                                  : id == kOpponents ? 4u * add_opponents : id == kRewards ? 8u * add_rewards : 0u;
        ps2::st32(out, id), ps2::st32(out + 4u, n + add);
        for (std::uint32_t i = 0; i < n; i += 4u) ps2::st32(out + 8u + i, ps2::ld32(data + i));
        if (id == kRewards) {  // EventReward {nType 0 car / 1 track, the car / track, skin 1 / direction, 0, nTest (post_load)}
            rewards_out = out + 8u;
            std::uint32_t w = out + 8u + n;
            for (std::uint32_t k = 0; k < n_extra + static_cast<std::uint32_t>(kStockMax); ++k) {
                const std::uint32_t at_disc = k < n_extra ? 0u : stock_at[k - n_extra + 1u];
                if (k >= n_extra && !at_disc) continue;
                for (const EventConfig::Reward &r : reward_entries(k < n_extra ? g_t->config[k] : g_t->stock[k - n_extra + 1u], at_disc ? ps2::ld8(at_disc + 0x3Eu) : 0u)) {
                    ps2::st32(w, (r.track ? 1u : 0u) | static_cast<std::uint32_t>(r.item) << 8 | static_cast<std::uint32_t>(r.track ? r.dir : 1) << 16);
                    ps2::st32(w + 4u, 1), w += 8u;
                }
            }
        }
        if (id == kCars) cars_out = out + 8u;
        if (id == kTracks) tracks_out = out + 8u;
        if (id == kCars) {  // EventCar: nGoalNumber 0xFFFF (none), nCarNumber, skin 0, usage 0 (as the game's own)
            std::uint32_t w = out + 8u + n;
            for (const EventConfig &e : g_t->config)
                for (const int car : e.cars) ps2::st32(w, 0xFFFFu | static_cast<std::uint32_t>(car) << 16), w += 4u;
            for (const VanillaPool &v : pools)  // (H107) then the game's pool events' new pools
                for (const int car : v.cars) ps2::st32(w, 0xFFFFu | static_cast<std::uint32_t>(car) << 16), w += 4u;
            for (const EventConfig &e : g_t->stock)  // (2026-12-13) then the game's own events' cars from the file
                for (const int car : e.cars) ps2::st32(w, 0xFFFFu | static_cast<std::uint32_t>(car) << 16), w += 4u;
        }
        if (id == kTracks) {  // EventTrack: the class race's first track with ours (bits: track 0-7, alternate 8, direction 9,
                              // weather 10-11, time of day 12-13, laps 14-17, traffic 18-24, oncoming 25-31)
            std::uint32_t w = out + 8u + n;
            for (std::uint32_t k = 0; k < n_extra + static_cast<std::uint32_t>(kStockMax); ++k) {  // (the new events, then the game's own 1..32)
                const std::uint32_t from = k < n_extra ? donor[k] : stock_at[k - n_extra + 1u];
                const EventConfig &cfk = k < n_extra ? g_t->config[k] : g_t->stock[k - n_extra + 1u];
                if (!from) continue;
                const std::uint32_t template_index = static_cast<std::uint16_t>(ps2::ld16(from + 0x6Cu));  // aTracks[0]
                const std::uint32_t base = template_index < track_base ? ps2::ld32(tracks.data + 4u * template_index) : 0x00C8C000u;
                for (const EventConfig::Track &t : cfk.tracks) {
                    std::uint32_t v = base & ~0x3FFFFu;                       // traffic / oncoming kept
                    v |= static_cast<std::uint32_t>(t.track) & 0xFFu;
                    v |= static_cast<std::uint32_t>(t.reverse) << 9;
                    v |= static_cast<std::uint32_t>(t.weather) << 10;
                    v = t.time_of_day >= 0 ? (v & ~0x3000u) | static_cast<std::uint32_t>(t.time_of_day) << 12 : v | (base & 0x3000u);  // time of day
                    v |= static_cast<std::uint32_t>(t.laps) << 14;
                    if (t.traffic >= 0) v = (v & ~(0x7Fu << 18)) | static_cast<std::uint32_t>(t.traffic) << 18;
                    if (t.oncoming >= 0) v = (v & ~(0x7Fu << 25)) | static_cast<std::uint32_t>(t.oncoming) << 25;
                    ps2::st32(w, v), w += 4u;
                }
            }
        }
        if (id == kOpponents) {  // (the creator) EventOpponent {car, skin 0, skill, 0}
            std::uint32_t w = out + 8u + n;
            for (const EventConfig &e : g_t->config)
                for (const EventConfig::Opponent &o : e.opponent_cars) ps2::st32(w, static_cast<std::uint32_t>(o.car) | static_cast<std::uint32_t>(o.skill) << 16), w += 4u;
            for (const EventConfig &e : g_t->stock)
                for (const EventConfig::Opponent &o : e.opponent_cars) ps2::st32(w, static_cast<std::uint32_t>(o.car) | static_cast<std::uint32_t>(o.skill) << 16), w += 4u;
        }
        if (id == kGoals) {
            goal_index = n / 8u;
            for (std::uint32_t k = 0; k < n_extra; ++k) {  // win S<n>
                const std::uint32_t g = out + 8u + n + 8u * k;
                ps2::st16(g, 1), ps2::st16(g + 2u, static_cast<std::uint16_t>(kExtraEvents[k].number)), ps2::st32(g + 4u, goal_data(g_t->config[k]));
            }
        }
        if (id == kEvents) {
            g_t->extra_at = out + 8u + n;
            std::uint32_t next_car = car_base, next_track = track_base, next_opponent = opponent_base, next_reward = reward_base;
            {  // (H107) the game's pool events: their new pools, after the new events' configured cars in the car table
                std::uint32_t pool_car = car_base;
                for (const EventConfig &e : g_t->config) pool_car += static_cast<std::uint32_t>(e.cars.size());
                for (const VanillaPool &v : pools) {
                    for (std::uint32_t ev = out + 8u; !v.cars.empty() && ev + kInfoSize <= out + 8u + n; ev += kInfoSize)
                        if (ps2::ld8(ev + 0x28u) == v.event) {
                            ps2::st8(ev + 0x3Bu, static_cast<std::uint8_t>(v.cars.size()));  // nCars
                            for (std::uint32_t i = 0; i < 20u; ++i)
                                ps2::st16(ev + 0x44u + 2u * i, i < v.cars.size() ? static_cast<std::uint16_t>(pool_car + i) : 0);
                        }
                    pool_car += static_cast<std::uint32_t>(v.cars.size());
                }
                static int told = 0;
                if (told++ < 2)
                    std::fprintf(stderr, "[events] the game's pool events' new pools: event 1 E %zu cars, 10 / 14 D1 %zu, 26 B %zu\n", pools[0].cars.size(),
                                 pools[1].cars.size(), pools[3].cars.size());
            }
            // (H106) the configurator's cars and tracks, (the creator) the rest; with_kind 0: a game event's (post_load sets it)
            const auto apply = [&](std::uint32_t e, const EventConfig &cf, bool with_kind) {
                if (rewards.data) {  // (rewards) its entries after the event's own in aRewards; the table's are written in this order
                    const std::uint32_t own = ps2::ld8(e + 0x3Eu);
                    const std::vector<EventConfig::Reward> list = reward_entries(cf, own);
                    for (std::uint32_t i = 0; i < list.size(); ++i) {
                        ps2::st16(e + 0x8Cu + 2u * (own + i), static_cast<std::uint16_t>(next_reward + i));
                        g_t->placed.push_back({e, own + i, 8u * (next_reward + i), list[i]});  // (entry: its offset in the table until the loop ends)
                    }
                    if (!list.empty()) {
                        ps2::st8(e + 0x3Eu, static_cast<std::uint8_t>(own + list.size()));
                        g_t->reward_counts.push_back({e, static_cast<std::uint8_t>(own), static_cast<std::uint8_t>(own + list.size())});
                        next_reward += static_cast<std::uint32_t>(list.size());
                    }
                }
                if (!cf.cars.empty()) {
                    ps2::st8(e + 0x3Bu, static_cast<std::uint8_t>(cf.cars.size()));  // nCars
                    for (std::uint32_t i = 0; i < 20u; ++i)
                        ps2::st16(e + 0x44u + 2u * i, i < cf.cars.size() ? static_cast<std::uint16_t>(next_car + i) : 0);
                    next_car += static_cast<std::uint32_t>(cf.cars.size());
                }
                if (!cf.tracks.empty()) {
                    ps2::st8(e + 0x3Cu, static_cast<std::uint8_t>(cf.tracks.size()));  // nTracks
                    for (std::uint32_t i = 0; i < 8u; ++i)
                        ps2::st16(e + 0x6Cu + 2u * i, i < cf.tracks.size() ? static_cast<std::uint16_t>(next_track + i) : 0);
                    next_track += static_cast<std::uint32_t>(cf.tracks.size());
                }
                // (the creator, EVENTS.md section 2) the rest of the event, each only when the file sets it
                if (cf.kind >= 0 && with_kind) ps2::st8(e + 0x29u, static_cast<std::uint8_t>(cf.kind));
                if (!cf.opponent_cars.empty() && opponents.data) {  // the listed opponents: aOpponents, nOpponents, select explicit
                    const std::uint32_t m = static_cast<std::uint32_t>(cf.opponent_cars.size());
                    ps2::st8(e + 0x3Fu, static_cast<std::uint8_t>(m)), ps2::st8(e + 0x2Bu, 2);
                    for (std::uint32_t i = 0; i < 7u; ++i) ps2::st16(e + 0x9Cu + 2u * i, i < m ? static_cast<std::uint16_t>(next_opponent + i) : 0);
                    next_opponent += m;
                } else {
                    // (explicit with no list: the donor's opponents, its first `count`)
                    if (cf.opponents >= 0) ps2::st8(e + 0x3Fu, static_cast<std::uint8_t>(cf.opponents));
                    if (cf.select >= 0) ps2::st8(e + 0x2Bu, static_cast<std::uint8_t>(cf.select));
                }
                if (cf.boost >= 0.0f) stf(e + 0xACu, cf.boost);
                if (cf.cops >= 0) {
                    ps2::st8(e + 0x2Cu, static_cast<std::uint8_t>(cf.cops)), ps2::st32(e + 0x30u, static_cast<std::uint32_t>(cf.cop_strength));
                    ps2::st8(e + 0x34u, static_cast<std::uint8_t>(cf.roadblocks)), ps2::st8(e + 0x35u, static_cast<std::uint8_t>(cf.spikes));
                    ps2::st8(e + 0x36u, static_cast<std::uint8_t>(cf.smoke)), ps2::st8(e + 0x37u, static_cast<std::uint8_t>(cf.tickets));
                    ps2::st8(e + 0x38u, static_cast<std::uint8_t>(cf.helicopter));
                }
                if (cf.beacop_roadblocks >= 0) ps2::st8(e + 0x39u, static_cast<std::uint8_t>(cf.beacop_roadblocks)), ps2::st8(e + 0x3Au, static_cast<std::uint8_t>(cf.beacop_choppers));
                if (cf.damage >= 0) ps2::st32(e + 0xB8u, static_cast<std::uint32_t>(cf.damage));
            };
            for (std::uint32_t k = 0; k < n_extra; ++k) {
                const std::uint32_t e = g_t->extra_at + kInfoSize * k;
                char label[8];
                extra_label(kExtraEvents[k].number, label);
                for (std::uint32_t i = 0; i < kInfoSize; i += 4u) ps2::st32(e + i, ps2::ld32(donor[k] + i));
                ps2::st8(e + 0x2Au, static_cast<std::uint8_t>(native::car_classes::game_class(event_class(kExtraEvents[k].number))));  // nClass
                for (std::uint32_t i = 0; i < 32u; ++i) ps2::st8(e + 8u + i, i < std::strlen(label) ? static_cast<std::uint8_t>(label[i]) : 0);  // sName
                ps2::st8(e + 0x28u, static_cast<std::uint8_t>(kExtraEvents[k].number));  // nNumber
                ps2::st8(e + 0x29u, 0);                                                  // nType: race (post_load: a tournament)
                if (ps2::ld8(donor[k] + 0x29u) != 0) ps2::st8(e + 0x3Cu, 1);             // (a knockout / tournament donor: its first track)
                ps2::st8(e + 0x3Eu, 0);                                                  // nRewards
                ps2::st8(e + 0x3Du, 0);   // nGoals (no parent)
                ps2::st16(e + 0x7Cu, 0);  // aGoals[0]
                ps2::st32(e + 0xB0u, g_t->title_id + k), ps2::st32(e + 0xB4u, g_t->description_id + k);
                ps2::st16(e + 0x42u, static_cast<std::uint16_t>(goal_index + k));  // nObjective: its "win"
                apply(e, g_t->config[k], true);
            }
            // (2026-12-13) the game's own events the file changes, in number order as their cars / tracks / opponents were added
            // (the cars after the pools': a pool event with cars in the file takes the file's)
            g_t->stock_at = out + 8u, g_t->stock_size = n;
            for (const VanillaPool &v : pools) next_car += static_cast<std::uint32_t>(v.cars.size());
            for (int number = 1; number <= kStockMax; ++number)
                for (std::uint32_t ev = out + 8u; ev + kInfoSize <= out + 8u + n; ev += kInfoSize)
                    if (static_cast<std::int8_t>(ps2::ld8(ev + 0x28u)) == number) {
                        apply(ev, g_t->stock[number], false);
                        static int said = 0;
                        if (any_set(g_t->stock[number]) && cars_out && tracks_out && said++ < 12) {  // as the game now holds it
                            std::string cs, ts;
                            for (std::uint32_t i = 0; i < ps2::ld8(ev + 0x3Bu) && i < 20u; ++i)
                                cs += " " + std::to_string(ps2::ld8(cars_out + 4u * static_cast<std::uint16_t>(ps2::ld16(ev + 0x44u + 2u * i)) + 2u));
                            for (std::uint32_t i = 0; i < ps2::ld8(ev + 0x3Cu) && i < 8u; ++i) {
                                const std::uint32_t v = ps2::ld32(tracks_out + 4u * static_cast<std::uint16_t>(ps2::ld16(ev + 0x6Cu + 2u * i)));
                                ts += " " + std::to_string(v & 0xFFu) + (v >> 9 & 1u ? "r" : "") + "x" + std::to_string(v >> 14 & 15u);
                            }
                            std::fprintf(stderr, "[events] the game's event %d with the file's changes: cars%s; tracks%s; opponents %u (select %u, catch-up %.2f); cops %u (strength %u)\n",
                                         number, cs.c_str(), ts.c_str(), ps2::ld8(ev + 0x3Fu), ps2::ld8(ev + 0x2Bu), ldf(ev + 0xACu), ps2::ld8(ev + 0x2Cu), ps2::ld32(ev + 0x30u));
                        }
                        break;
                    }
        }
        out += 8u + n + add, at += 8u + n;
    }
    for (PlacedReward &p : g_t->placed) p.entry += rewards_out;
    if (!rewards_out) g_t->placed.clear(), g_t->reward_counts.clear();
    ps2::st32(copy, kTreeChunk), ps2::st32(copy + 4u, out - copy - 8u);
    static int told = 0;
    if (told++ < 6)
        std::fprintf(stderr, "[events] the %s tree loaded with %d new events (%d..%d; their goals from %u; %u cars, %u tracks set) from our copy 0x%08X (%u bytes)\n",
                     g_t->name, kExtraCount, kFirstExtra, kFirstExtra + kExtraCount - 1, goal_index, add_cars, add_tracks, copy, out - copy);
    // the game's own loader on the copy, then ours
    const ps2::Reg128 ra = c.r[31];
    c.r[4].sd[0] = static_cast<std::int32_t>(copy);
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::LoaderEventTree, 32);
        reentry = false;
    }
    c.r[31] = ra;
    post_load();
    const ps2::Reg128 v0 = c.r[2];  // (the loader's answer: kept over our calls - 2026-12-24, the rewards' states asked before it was
                                    // kept overwrote it: the game took the load as failed and the Hot Pursuit tree was never loaded)
    // (2026-12-24, the release earns its unlocks: the lead's R1, Challenge mode's car select had every car of ours open) each
    // reward's state now, for the questions asked while no tree is loaded (the Challenge car select: pUltimateTree 0)
    g_t->tree = ps2::ld32(g_t == &g_trees[0] ? game::pUltimateTree : game::pHotPursuitTree);
    g_t->earned.assign(g_t->placed.size(), 0);
    for (std::size_t i = 0; i < g_t->placed.size(); ++i)
        g_t->earned[i] = (call_int(c, game::EventInfo_IsRewardUnlocked, g_t->placed[i].info, g_t->placed[i].n) & 0xFFu) ? 1 : 0;
    if (championship) build_custom(c, cars, tracks, events, opponents);  // (the Custom tree, after the real one)
    c.r[2] = v0;
    return true;  // (v0: the game's answer)
}

// tEventLeaf::IsFogOfWarred(this): S1 is on a whitelist (the lead 2026-11-16): never fogged, always shown - red when
// locked, blue when unlocked (it has no parents: the game would fog it whenever it is locked)
bool fog_of_war(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return false;
    const std::uint32_t leaf = c.r[4].w[0], info = leaf ? ps2::ld32(leaf + 0x14u) : 0;
    if (!extra(info) && custom_index(info) < 0) return false;  // (H104: every new event; the Custom tree's)
    c.r[2].sd[0] = 0;
    return true;
}

// tEventBlurb::RedrawActiveEvent(this): for S1 the details' "Event %d" (GetTranslatedString 0x111AF) answers "Event S1"
bool redraw_blurb(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry || !native::modern_mode::on()) return false;
    const ExtraEvent *x = extra(ps2::ld32(c.r[4].w[0] + 4u));  // tEventBlurb::pActiveEvent
    if (!x) return false;
    use_tree_of(ps2::ld32(c.r[4].w[0] + 4u));
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true, g_blurb_number = x->number;
        ps2::call(c, game::tEventBlurb_RedrawActiveEvent, 32);
        reentry = false, g_blurb_number = 0;
    }
    c.r[31] = ra;
    return true;
}

}  // namespace

// a title (kText, 0x80) or a description (its own room, as long as the game's own buffer for it) where the game reads it
std::uint32_t put_text(const char *t, bool title) {
    const std::uint32_t at = title ? kText : native::modern_memory::kEventDescription, size = title ? 0x80u : native::modern_memory::kEventDescriptionSize;
    const std::size_t length = std::min<std::size_t>(std::strlen(t), size - 1u);
    for (std::uint32_t i = 0; i < size; ++i) ps2::st8(at + i, i < length ? static_cast<std::uint8_t>(t[i]) : 0);
    return at;
}

std::uint32_t text(std::uint32_t id) {
    // (2026-12-23, the lead's R1: "EVENT 38 PASSED" for D2) a new event's results and objective: its label, as the tree shows it.
    // The game prints the event's number into these with "%d": the text handed back has the label in its place (the number,
    // still passed, is left unused)
    if (g_raced_number >= kFirstExtra && native::modern_mode::on()) {
        const char *with = id == 0xDE4A4u ? "EVENT %s PASSED" : id == 0xDE4A5u ? "EVENT %s FAILED" : id == 0x4BCEAu ? "Event %s Results" : id == 0xF619u ? "Event %s Objective:" : nullptr;
        if (with) {
            char label[8], t[48];
            extra_label(g_raced_number, label);
            std::snprintf(t, sizeof t, with, label);
            return put_text(t, true);
        }
    }
    if (g_blurb_number && id == kEventNumberText) {  // "Event %d" for a new event: "Event S<n>"
        char t[16];
        char label[8];
        extra_label(g_blurb_number, label);
        std::snprintf(t, sizeof t, "Event %s", label);
        for (std::uint32_t i = 0; i < 0x10u; ++i) ps2::st8(kText + 0x80u + i, i < std::strlen(t) ? static_cast<std::uint8_t>(t[i]) : 0);
        return kText + 0x80u;
    }
    if (!native::modern_mode::on()) return 0;
    // (the tree screen's heading, 0x272A "Championship" for World Racing: "Custom Events" while the Custom tree is open)
    if (id == 0x272Au && g_custom_on && g_custom_tree) {
        const char kHeading[] = "Custom Events";
        for (std::uint32_t i = 0; i < sizeof kHeading; ++i) ps2::st8(kText + i, static_cast<std::uint8_t>(kHeading[i]));
        return kText;
    }
    // (the Custom tree's titles / descriptions: the file's, else "Custom <n>")
    if ((id >= kCustomTitle && id < kCustomTitle + kCustomMax) || (id >= kCustomDescription && id < kCustomDescription + kCustomMax)) {
        const bool is_title = id < kCustomDescription;
        const std::uint32_t k = id - (is_title ? kCustomTitle : kCustomDescription);
        const std::uint32_t first = g_custom_tree ? ps2::ld32(g_custom_tree + 0x3Cu) : 0;
        const int number = first && k < ps2::ld32(g_custom_tree + 0x44u) ? static_cast<std::int8_t>(ps2::ld8(first + kInfoSize * k + 0x28u)) : 0;
        if (number < 1 || number > kCustomMax) return 0;
        const EventConfig &cf = g_custom[number - 1];
        char t[native::modern_memory::kEventDescriptionSize];
        if (is_title) std::snprintf(t, sizeof t, "%s", cf.title.empty() ? ("Custom " + std::to_string(number)).c_str() : cf.title.c_str());
        else std::snprintf(t, sizeof t, "%s", cf.description.empty() ? "One of your own events (the workbench's Events page)" : cf.description.c_str());
        return put_text(t, is_title);
    }
    const std::uint32_t n = static_cast<std::uint32_t>(kExtraCount);
    for (const TreeEvents &te : g_trees)  // (a game event's description from the file: post_load)
        if (id > te.description_id + kStockText && id <= te.description_id + kStockText + static_cast<std::uint32_t>(kStockMax)) {
            const EventConfig &cf = te.stock[id - te.description_id - kStockText];
            if (cf.description.empty()) return 0;
            char t[native::modern_memory::kEventDescriptionSize];
            std::snprintf(t, sizeof t, "%s", cf.description.c_str());
            return put_text(t, false);
        }
    const TreeEvents *tree = nullptr;
    bool title = false;
    for (const TreeEvents &te : g_trees)
        if ((id >= te.title_id && id < te.title_id + n) || (id >= te.description_id && id < te.description_id + n)) tree = &te, title = id < te.title_id + n && id >= te.title_id;
    if (!tree) return 0;
    const std::uint32_t k = id - (title ? tree->title_id : tree->description_id);
    g_t = &g_trees[tree->type];  // (its label: its own tree's class)
    char label[8];
    extra_label(kFirstExtra + static_cast<int>(k), label);
    char t[native::modern_memory::kEventDescriptionSize];
    const EventConfig &cf = tree->config[k];
    if (title) std::snprintf(t, sizeof t, "%s", cf.title.empty() ? label : cf.title.c_str());
    else if (!cf.description.empty()) std::snprintf(t, sizeof t, "%s", cf.description.c_str());
    else std::snprintf(t, sizeof t, "%s: a custom event (Modern mode)", label);
    return put_text(t, title);
}

bool custom_ready() { return native::modern_mode::on() && g_custom_tree != 0; }

// the main menu's CUSTOM EVENTS (track_editor_menu.cpp): what World Racing's Championship item does (CopsOffModeSelect::
// HandleEvent: Fred.GameType FRED_ULTIMATE_GAME, NumPlayerCars 1, SelectedEventData.SelectedTreeType 0 / LastViewState 0,
// the "View Event Tree" screen), with GetEventTree answering the Custom tree; ChangeToScreen(name, 1) as the main menu does
void open_custom(ps2::Cpu &c) {
    g_custom_on = true;
    const std::uint32_t fred = game::Fred;
    ps2::st32(fred + 0x1072Cu, 8u);  // GameType: FRED_ULTIMATE_GAME
    ps2::st32(fred + 0x10734u, 1u);  // NumPlayerCars
    // SelectedEventData: beta +0x160, release +0x164 (its CopsOffModeSelect::HandleEvent: a0 = Fred + 356 for SetTreeType; the
    // release's Fred grew by 4 before it: RELEASE_STRUCTS.md); an old tree type 1 there sent the tree view looking for a Hot
    // Pursuit event in our tree, forever (the first try, 2026-11-24: the release hung in ChangeToScreen)
    const std::uint32_t selected = fred + (game::kRelease ? 0x164u : 0x160u);
    ps2::st32(selected + 0x0u, 0u);  // SelectedTreeType
    ps2::st32(selected + 0xCu, 0u);  // LastViewState
    // SelectedChallengeEvent (+0x8, tree type 0's): the tree view opens on that event's leaf and reads it unchecked
    // (tEventTreeView::tEventTreeView: FindLeafByEventNumber(GetSelectedEvent())->pInfo), so a Championship event our tree
    // lacks hung it (2026-11-24): our first event's number while the Custom tree is open; the Championship's put back after
    if (!g_custom_selected_kept) g_custom_selected = ps2::ld32(selected + 0x8u), g_custom_selected_kept = true;
    if (g_custom_tree && ps2::ld32(g_custom_tree + 0x44u))
        ps2::st32(selected + 0x8u, static_cast<std::uint32_t>(static_cast<std::int8_t>(ps2::ld8(ps2::ld32(g_custom_tree + 0x3Cu) + 0x28u))));
    // the screens change in the game's own code, not from here (2026-11-24: ChangeToScreen called from the hook hung in the
    // tree screen's set-up): the main menu goes on as for WORLD RACING (track_editor_menu.cpp rewrites the item), and the
    // World Racing menu's first tick is handed "Championship picked" (cops_off_event): its own code opens the tree
    g_custom_pending = true;
    (void)c;
    std::fprintf(stderr, "[events] CUSTOM EVENTS: the Custom tree (%s), through World Racing's Championship\n", g_custom_tree ? "loaded" : "none: the Championship's shows");
}
// CopsOffModeSelect::Callback(msg, d) (static; HandleEvent is not reached as a call in the release): with CUSTOM EVENTS
// pending, the World Racing menu's first tick becomes MENUITEM_SELECT of its Championship item (MENUITEM_4, port 1): the
// game's own Championship path (SetTreeType, "View Event Tree")
bool cops_off_event(ps2::Cpu &c) {
    if (native::lan_menu::mode_select(c, false)) return true;  // (the World Racing menu's LAN Play page, lan_menu.cpp)
    if (!g_custom_pending || !native::modern_mode::on() || c.r[4].w[0] != 18u) return false;  // SCREEN_TICK
    g_custom_pending = false;
    const std::uint32_t d = native::modern_memory::kScratch + 0xF20u;  // ScreenCallbackData {ItemHash, Port, Param, Noise}
    ps2::st32(d, 0x52E039F5u), ps2::st32(d + 4u, 0u), ps2::st32(d + 8u, 0u), ps2::st32(d + 12u, 0u);
    c.r[4].sd[0] = 1, c.r[5].sd[0] = static_cast<std::int32_t>(d);  // MENUITEM_SELECT
    std::fprintf(stderr, "[events] CUSTOM EVENTS: World Racing's Championship picked for it\n");
    return false;  // the game's own Callback, with that message
}

void custom_off() {
    if (g_custom_on && g_custom_selected_kept)  // (the Championship's selected event back)
        ps2::st32(game::Fred + (game::kRelease ? 0x164u : 0x160u) + 0x8u, g_custom_selected);
    g_custom_on = false, g_custom_selected_kept = false;
}

// (H118's finding, EVENTS.md section 6) EventTree::SetRace(tree, RaceParameters *, EventInfo *) gives nMaxCops (+0x25C, both
// builds) 6 in the Hot Pursuit tree and 0 in every other, never reading EventInfo.nCops: the game's own runs, then an
// event of ours with a cops line (a new Championship event, a Custom one) gets its own count. Modern only; the game's
// own events keep the game's 0.
// (rewards) the file's rewards for a car type / a track and direction, while the trees are loaded: 0 none; else bit 0 one of
// them is earned (the game's own EventInfo::IsRewardUnlocked on our entry), bit 1 one of them is "or the game's condition"
int file_reward(ps2::Cpu &c, bool track, int item, int dir) {
    static const bool rlog = std::getenv("NFS_REWARD_LOG") != nullptr;
    if (rlog) {
        static int told = 0;
        std::size_t n = 0;
        for (const TreeEvents &t : g_trees) n += t.placed.size();
        if (told++ < 12)
            std::fprintf(stderr, "[events] reward asked: %s %d dir %d - Championship %08X (ours %08X), Hot Pursuit %08X (ours %08X), %zu rewards placed\n", track ? "track" : "car", item, dir,
                         ps2::ld32(game::pUltimateTree), g_trees[0].tree, ps2::ld32(game::pHotPursuitTree), g_trees[1].tree, n);
    }
    if (!native::modern_mode::on()) return 0;
    // (2026-12-24) with no tree loaded (Challenge mode's car select) each reward's state as last seen with one (loaded at the start,
    // asked again when an event is won): before, no answer there, every car of ours open
    // (2026-12-24: the Hot Pursuit tree's EventInfos were asked with only the Championship loaded - freed memory, its rewards read
    // as won, the lead's cars of Hot Pursuit events open) a tree's events are asked only while that tree is the one loaded
    int out = 0;
    for (TreeEvents &t : g_trees)  // (both trees' rewards)
        for (std::size_t i = 0; i < t.placed.size(); ++i) {
            const bool loaded = t.tree && ps2::ld32(&t == &g_trees[0] ? game::pUltimateTree : game::pHotPursuitTree) == t.tree;
            const PlacedReward &p = t.placed[i];
            if (p.r.track != track || p.r.item != item || (track && p.r.dir != dir)) continue;
            out |= 4 | (p.r.mode ? 2 : 0);
            if (out & 1) continue;
            bool won = i < t.earned.size() && t.earned[i];
            if (loaded) {
                won = (call_int(c, game::EventInfo_IsRewardUnlocked, p.info, p.n) & 0xFFu) != 0;
                if (i < t.earned.size()) t.earned[i] = won ? 1 : 0;
            }
            if (won) out |= 1;
        }
    // (the lead 2026-12-24: Unlock All opens "every event, car, track") our rewards too, while the release's row is on
    if (out && native::settings_menu::everything_unlocked()) out |= 1;  // (every build: the page decides, the lead 2026-12-25)
    return out;
}
// the game's events' lists without / with the file's rewards (for asking the game its own condition)
void hide_file_rewards(bool hide) {
    // (2026-12-24) each tree only while it is the one loaded: the Hot Pursuit tree's counts were written with only the Championship
    // loaded - into freed memory (the lead's crash on opening the Hot Pursuit tree after a car select)
    for (const TreeEvents &t : g_trees) {
        if (!t.tree || ps2::ld32(&t == &g_trees[0] ? game::pUltimateTree : game::pHotPursuitTree) != t.tree) continue;
        for (const RewardCount &r : t.reward_counts) ps2::st8(r.info + 0x3Eu, hide ? r.own : r.with_ours);
    }
}

const EventConfig *config_of(std::uint32_t info) {
    if (!info) return nullptr;
    if (custom_index(info) >= 0) {
        const int n = static_cast<std::int8_t>(ps2::ld8(info + 0x28u));
        return n >= 1 && n <= kCustomMax && g_custom[n - 1].exists ? &g_custom[n - 1] : nullptr;
    }
    TreeEvents *t = tree_events(info);  // (EventTree's type: 0 the Championship, 1 Hot Pursuit)
    if (!t) return nullptr;
    const int n = static_cast<std::int8_t>(ps2::ld8(info + 0x28u));
    return extra_event(n) ? &t->config[n - kFirstExtra] : n >= 1 && n <= kStockMax && any_set(t->stock[n]) ? &t->stock[n] : nullptr;
}

// ---- the mixed knockout (the lead 2026-12-19: "the cars that make it will advance to the next race which is regular race or
// knockout or lap knockout") ----
//
// The game's race knockout (EventInfo nType 3): after each race the last car is out (RaceEvent::PostResults writes its rank into
// EventKoState's eight 4-bit ranks: 0 = still in), SetupNextRace takes it from the grid, the tracks go round until one is left.
// Ours is that event with a type per track:
//     knockout       the last car out;
//     lap knockout   the race's own rule (RaceType 3: the last car out each lap): as many out as it has laps;
//     race           the final: everyone gets his place and the event is over.
// The race underway is worked out from the ranks (how many are out), so the state, its save and its restarts stay the game's.
struct Mixed {
    bool on = false;
    std::uint32_t state = 0;  // the event's pState: TheRaceEvent is this event's while they are the same
    EventConfig cf;
};
Mixed g_mixed;
struct TimedRace {
    std::uint32_t state = 0;
    int number = 0;
};
TimedRace g_timed;

constexpr std::uint32_t kEvState = 0x4u, kEvType = 0x6Au, kEvNumTracks = 0x70u, kEvOpponents = 0x74u, kEvTracks = 0xD4u, kEvResults = 0x150u;
constexpr std::uint32_t kRaceType = 0x20u;  // RaceParameters::RaceType: 1 race, 3 lap knockout, 4 race knockout
int stage_type(const EventConfig &cf, int i) {
    const std::size_t n = std::max<std::size_t>(cf.tracks.size(), 1), k = static_cast<std::size_t>(i) % n;
    return k < cf.stages.size() ? cf.stages[k] : 3;
}
int stage_out(const EventConfig &cf, int i, int left) {  // how many of `left` cars stage i puts out (a race: all get a place)
    const int type = stage_type(cf, i);
    if (type == 0 || left <= 1) return left;
    if (type == 3 || cf.tracks.empty()) return 1;
    return std::clamp(cf.tracks[static_cast<std::size_t>(i) % cf.tracks.size()].laps, 1, left - 1);
}
int ranks_set(std::uint32_t state) {
    int n = 0;
    for (std::uint32_t i = 0; i < 8; ++i) n += (ps2::ld8(state + i / 2u) >> (4u * (i & 1u)) & 15u) != 0;
    return n;
}
// the stage being raced with `out` of `cars` gone
int stage_now(const EventConfig &cf, int cars, int out) {
    int i = 0;
    for (int gone = 0; gone < out && i < 31; ++i) gone += stage_out(cf, i, cars - gone);
    return i;
}
int stage_count(const EventConfig &cf, int cars) {
    int i = 0;
    for (int left = cars; left > 1 && i < 31; ++i) left -= stage_out(cf, i, left);
    return std::max(i, 1);
}
bool mixed_race() {
    const std::uint32_t e = game::TheRaceEvent;
    return g_mixed.on && native::modern_mode::on() && ps2::ld16(e + kEvType) == 3u && ps2::ld32(e + kEvState) == g_mixed.state;
}
int mixed_stage() {
    return stage_now(g_mixed.cf, ps2::ld16(game::TheRaceEvent + kEvOpponents) + 1, ranks_set(g_mixed.state));
}

// EventTrack::SetRace(EventTrack *, RaceParameters *): StartRace, SetupNextRace and RestartEvent set the race's track by the
// count of cars out (one a race, the game's); ours by the stage, with its type
bool track_set_race(ps2::Cpu &c) {
    const std::uint32_t at = c.r[4].w[0], first = game::TheRaceEvent + kEvTracks, tracks = ps2::ld16(game::TheRaceEvent + kEvNumTracks);
    if (!mixed_race() || at < first || at >= first + 32u || !tracks) return false;
    const int stage = mixed_stage(), type = stage_type(g_mixed.cf, stage);
    c.r[4].sd[0] = static_cast<std::int32_t>(first + 4u * (static_cast<std::uint32_t>(stage) % tracks));
    ps2::st32(c.r[5].w[0] + kRaceType, type == 0 ? 1u : type == 2 ? 3u : 4u);
    const int cars = ps2::ld16(game::TheRaceEvent + kEvOpponents) + 1 - ranks_set(g_mixed.state);
    std::fprintf(stderr, "[events] mixed knockout: race %d, a %s, %d cars\n", stage + 1, type == 0 ? "race (the final)" : type == 2 ? "lap knockout" : "knockout", cars);
    return false;
}

// RaceEvent::PostResults(RaceEvent *): the ranks of the cars this race puts out (and of the winner when he is alone), then the
// game's own: the last car's again, the winner's of the last two, and on the release every car's place in this race (state
// +4: the grid of an event gone on with later)
void best_time(std::uint32_t e);
bool post_results(ps2::Cpu &c) {
    const std::uint32_t e = c.r[4].w[0];
    if (e != game::TheRaceEvent || !native::modern_mode::on()) return false;
    if (call_int(c, game::RaceEvent_RaceWasAborted, e) & 0xFFu) return false;
    if (g_timed.state && ps2::ld16(e + kEvType) == 1u && ps2::ld32(e + kEvState) == g_timed.state) best_time(e);
    if (!mixed_race()) return false;
    int left = 0, ranks[8] = {};
    for (std::uint32_t i = 0; i < 8; ++i)
        if (call_int(c, game::RaceEvent_RacerInTheRace, e, i) & 0xFFu) ++left, ranks[i] = static_cast<int>(ps2::ld32(e + kEvResults + 12u * i));
    const int stage = mixed_stage(), keep = left - stage_out(g_mixed.cf, stage, left);
    std::string out;
    for (std::uint32_t i = 0; i < 8; ++i)
        if (ranks[i] > 0 && (ranks[i] > keep || keep <= 1)) {
            call_int(c, game::EventKoState_SetRank, g_mixed.state, i, static_cast<std::uint32_t>(std::min(ranks[i], 8)));
            out += (i == 0 ? " player:" : " car " + std::to_string(i) + ":") + std::to_string(ranks[i]);
        }
    std::fprintf(stderr, "[events] mixed knockout: race %d over, %d of %d cars go on; places:%s\n", stage + 1, keep <= 1 ? 0 : keep, left, out.c_str());
    // the results screen calls everyone but the winner "Eliminated" after a lap knockout (the game's runs until one is left):
    // as after a knockout, the times of the cars that go on (restart_race puts the type back)
    if (stage_type(g_mixed.cf, stage) == 2 && keep > 1) ps2::st32(game::TheRaceParameters + kRaceType, 4u);
    return false;
}

// RaceEvent::RestartRace(RaceEvent *): the state before the race again (the game's), and that race's type
bool restart_race(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry || c.r[4].w[0] != game::TheRaceEvent || !mixed_race()) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::RaceEvent_RestartRace, 32);
        reentry = false;
    }
    c.r[31] = ra;
    const int type = stage_type(g_mixed.cf, mixed_stage());
    ps2::st32(game::TheRaceParameters + kRaceType, type == 0 ? 1u : type == 2 ? 3u : 4u);
    return true;
}

// RaceEvent::GetRaceIndex / GetRaceCount: the screens' "Race n of m"; FrontendDatabase::StartRace takes the index off the
// player's grid place (a car out a race, the game's): the cars out there
bool event_race_index(ps2::Cpu &c) {
    if (c.r[4].w[0] != game::TheRaceEvent || !mixed_race()) return false;
    const std::uint32_t ra = c.r[31].w[0];
    if (ra >= game::FrontendDatabase_StartRace && ra < game::FrontendDatabase_StartRace + 0x400u) return false;
    c.r[2].d[0] = static_cast<std::uint32_t>(mixed_stage());
    return true;
}
bool event_race_count(ps2::Cpu &c) {
    if (c.r[4].w[0] != game::TheRaceEvent || !mixed_race()) return false;
    c.r[2].d[0] = static_cast<std::uint32_t>(stage_count(g_mixed.cf, ps2::ld16(game::TheRaceEvent + kEvOpponents) + 1));
    return true;
}

// RaceEvent::IsThereAnotherRace(RaceEvent *): while the player is still in
bool another_race(ps2::Cpu &c) {
    if (c.r[4].w[0] != game::TheRaceEvent || !mixed_race()) return false;
    const bool aborted = call_int(c, game::RaceEvent_RaceWasAborted, game::TheRaceEvent) & 0xFFu;
    c.r[2].d[0] = !aborted && (ps2::ld8(g_mixed.state) & 15u) == 0 && ranks_set(g_mixed.state) > 0;
    return true;
}

// RaceEvent::SetupNextRace(RaceEvent *): the game takes the last car from the grid; the others out with it first
bool setup_next_race(ps2::Cpu &c) {
    const std::uint32_t e = c.r[4].w[0];
    if (e != game::TheRaceEvent || !mixed_race()) return false;
    const std::uint32_t last = call_int(c, game::RaceEvent_GetLastPlace, e);
    for (std::uint32_t i = 1; i < 8; ++i) {
        const std::uint32_t rank = call_int(c, game::EventKoState_GetRank, g_mixed.state, i);
        if (i == last || !rank || !(call_int(c, game::RaceEvent_RacerInTheRace, e, i) & 0xFFu)) continue;
        call_int(c, game::RaceParameters_EliminateDriver, game::TheRaceParameters, 99u + i, rank);  // (driver numbers: the player 0, the AI 100..)
    }
    return false;
}

// RaceEvent::RacerEliminated(RaceEvent *, int): the game asks the ranks only in a race of type race knockout
bool racer_eliminated(ps2::Cpu &c) {
    if (c.r[4].w[0] != game::TheRaceEvent || !mixed_race()) return false;
    c.r[2].d[0] = call_int(c, game::EventKoState_GetRank, g_mixed.state, c.r[5].w[0]) != 0;
    return true;
}
// FrontendDatabase::IsMultiTrack: by the race's type (race knockout / tournament); the end screen's "next race" needs it
bool fred_multi_track(ps2::Cpu &c) {
    if (!mixed_race() || !(call_int(c, game::FrontendDatabase_UseTheRaceEvent, game::Fred) & 0xFFu)) return false;
    c.r[2].d[0] = 1;
    return true;
}
// EventInfo::GetRaceIndex / GetRaceCount (the tree's "race n of m", the track it names)
bool info_race_index(ps2::Cpu &c) {
    const std::uint32_t info = c.r[4].w[0];
    const EventConfig *cf = native::modern_mode::on() ? config_of(info) : nullptr;
    if (!cf || !cf->mixed || !ps2::ld32(info + 4u)) return false;
    const int cars = ps2::ld8(info + 0x3Fu) + 1, n = stage_now(*cf, cars, ranks_set(ps2::ld32(info + 4u)));
    c.r[2].d[0] = static_cast<std::uint32_t>(n) % std::max<std::uint32_t>(static_cast<std::uint32_t>(cf->tracks.size()), 1u);
    return true;
}
bool info_race_count(ps2::Cpu &c) {
    const std::uint32_t info = c.r[4].w[0];
    const EventConfig *cf = native::modern_mode::on() ? config_of(info) : nullptr;
    if (!cf || !cf->mixed) return false;
    c.r[2].d[0] = static_cast<std::uint32_t>(stage_count(*cf, ps2::ld8(info + 0x3Fu) + 1));
    return true;
}

// (the lead 2026-12-19: "52 will set a time myself, then that is the default one to beat") each time trial's best time, kept
// beside the events' file ("best_times.txt": "<tree> <event> <seconds>"): the Events page offers it as the time to beat
const char *g_timed_tree = "championship";  // (the tree of the timed race set last: set_race)
void best_time(std::uint32_t e) {
    const std::uint32_t t = ps2::ld32(e + kEvResults + 4u);
    if (!t || t == 0x7FFFFFFFu) return;
    const std::string file = (std::filesystem::path(g_trees[0].path()).parent_path() / "best_times.txt").string(), tree = g_custom_on ? "custom" : g_timed_tree;
    const double seconds = static_cast<double>(t) / 4000.0;
    std::map<std::pair<std::string, int>, double> best;
    if (std::ifstream in(file); in) {
        std::string k;
        int n;
        for (double v; in >> k >> n >> v;) best[{k, n}] = v;
    }
    const auto it = best.find({tree, g_timed.number});
    std::fprintf(stderr, "[events] time trial %d: %.3f s%s\n", g_timed.number, seconds, it == best.end() || seconds < it->second ? " (the best so far)" : "");
    if (it != best.end() && it->second <= seconds) return;
    best[{tree, g_timed.number}] = seconds;
    std::ofstream out(file);
    for (const auto &[k, v] : best) {
        char b[96];
        std::snprintf(b, sizeof b, "%s %d %.3f\n", k.first.c_str(), k.second, v);
        out << b;
    }
}

// EventTree::CalcStatePointers(this, buffer, size, align) (2026-12-23): the game's own, then the new events' (and the game's events
// whose kind the file changed) progress pointers back to ours. Besides the tree's load (where post_load sets them after it), the
// release's MemcardTester::OverwriteFred calls it on both trees whenever a save loads.
bool calc_state_pointers(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry || !native::modern_mode::on()) return false;
    const std::uint32_t tree = c.r[4].w[0];
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::EventTree_CalcStatePointers, 32);
        reentry = false;
    }
    c.r[31] = ra;
    const std::uint32_t type = tree ? ps2::ld32(tree + 0x8u) : 9u;
    if (type > 1u) return true;
    int put = 0;
    for (const auto &[info, state] : g_trees[type].ours)
        if (ps2::ld32(info) == tree && ps2::ld32(info + 4u) != state) ps2::st32(info + 4u, state), ++put;  // (EventInfo::pTree: this tree's own)
    static int told = 0;
    if (put && told++ < 6) std::fprintf(stderr, "[events] the %s tree's state pointers recalculated (a save loaded?): %d events' progress ours again\n", g_trees[type].name, put);
    return true;
}

// FormatUnlockBlurbForCar(buffer, size, car, game type, player) / FormatUnlockBlurbForTrack(buffer, size, track, direction)
// (2026-12-23, the lead): the car / track select's lock note on a new event's reward ("Complete Championship Event 42 ...": the
// texts 0xC030 / 0xC031 / 0xD6D9 / 0xD6DA given the EventInfo's number by %d) says the event's label (D2, S3), as its tree does.
// The game's own runs; then, for a reward of a new event, the number in the note is swapped for the label.
bool unlock_blurb(ps2::Cpu &c, bool track) {
    static bool reentry = false;
    if (reentry || !native::modern_mode::on()) return false;
    const std::uint32_t buffer = c.r[4].w[0], size = c.r[5].w[0], item = c.r[6].w[0], other = c.r[7].w[0];  // (other: the direction / the game type)
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, track ? game::FormatUnlockBlurbForTrack : game::FormatUnlockBlurbForCar, 32);
        reentry = false;
    }
    c.r[31] = ra;
    if (!buffer || size < 2u) return true;
    // (the car's note is a task's or the cop chase's before an event's: the game's own order)
    if (track ? !call_int(c, game::IsTrackAnEventReward, item, other) : call_int(c, game::IsCarATaskReward, item, other) || !call_int(c, game::IsCarAnEventReward, item))
        return true;
    const std::uint32_t info = track ? call_int(c, game::FindEventThatTrackIsARewardFor, item, other) : call_int(c, game::FindEventThatCarIsARewardFor, item);
    const int number = info && custom_index(info) < 0 ? static_cast<std::int8_t>(ps2::ld8(info + 0x28u)) : 0;
    if (number < kFirstExtra) return true;
    TreeEvents *const was = g_t;
    use_tree_of(info);  // (its class: its own tree's)
    char label[8];
    extra_label(number, label);
    g_t = was;
    if (!label[0]) return true;
    std::string note;
    for (std::uint32_t i = 0; i + 1 < size; ++i) {
        const char ch = static_cast<char>(ps2::ld8(buffer + i));
        if (!ch) break;
        note += ch;
    }
    const std::string digits = std::to_string(number);
    for (std::size_t at = note.find(digits); at != std::string::npos; at = note.find(digits, at + 1)) {
        const bool alone = (at == 0 || !std::isdigit(static_cast<unsigned char>(note[at - 1]))) &&
                           (at + digits.size() >= note.size() || !std::isdigit(static_cast<unsigned char>(note[at + digits.size()])));
        if (!alone) continue;
        note.replace(at, digits.size(), label);
        const std::size_t length = std::min<std::size_t>(note.size(), size - 1u);
        for (std::size_t i = 0; i < length; ++i) ps2::st8(buffer + static_cast<std::uint32_t>(i), static_cast<std::uint8_t>(note[i]));
        ps2::st8(buffer + static_cast<std::uint32_t>(length), 0);
        static int told = 0;
        if (told++ < 6) std::fprintf(stderr, "[events] the lock note of %s %u: event %d -> %s (\"%s\")\n", track ? "track" : "car", item, number, label, note.c_str());
        break;
    }
    return true;
}
bool unlock_blurb_car(ps2::Cpu &c) { return unlock_blurb(c, false); }
bool unlock_blurb_track(ps2::Cpu &c) { return unlock_blurb(c, true); }

bool set_race(ps2::Cpu &c) {
    static bool reentry = false;  // (the call below enters this hook again: that one runs the game's own code)
    if (reentry || !native::modern_mode::on()) return false;
    const std::uint32_t race = c.r[5].w[0], info = c.r[6].w[0];  // (before the call: it does not keep a1 / a2)
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::EventTree_SetRace, 32);
        reentry = false;
    }
    c.r[31] = ra;
    const EventConfig *cf = config_of(info);
    g_raced_number = info && custom_index(info) < 0 ? static_cast<std::int8_t>(ps2::ld8(info + 0x28u)) : 0;  // (its results' texts: text())
    if (g_raced_number) use_tree_of(info);
    g_mixed = Mixed{}, g_timed = TimedRace{};
    if (cf && cf->mixed) g_mixed = Mixed{true, ps2::ld32(info + 4u), *cf};
    if (cf && cf->kind == 1) g_timed = TimedRace{ps2::ld32(info + 4u), static_cast<std::int8_t>(ps2::ld8(info + 0x28u))};
    if (const TreeEvents *t = cf ? tree_events(info) : nullptr) g_timed_tree = t->type == 1 ? "hotpursuit" : "championship";  // (best_times.txt's tree)
    if (cf && cf->cops >= 0 && race) {
        ps2::st32(race + 0x25Cu, static_cast<std::uint32_t>(cf->cops));  // RaceParameters::nMaxCops
        std::fprintf(stderr, "[events] event %d: %d cops (strength %d; roadblocks %d spikes %d smoke %d tickets %d helicopter %d)\n",
                     static_cast<std::int8_t>(ps2::ld8(info + 0x28u)), cf->cops, cf->cop_strength, cf->roadblocks, cf->spikes, cf->smoke,
                     cf->tickets, cf->helicopter);
    }
    // (difficulty) the race's OpponentStrength (RaceParameters +0x2F4; EventTree::SetRace leaves it as the last race set it):
    // what Fred draws each random / same-as-the-player opponent's skill by
    if (cf && cf->difficulty >= 0 && race) {
        const int strength = cf->difficulty <= 3 ? 0 : cf->difficulty <= 6 ? 1 : 2;
        ps2::st32(race + 0x2F4u, static_cast<std::uint32_t>(strength));
        std::fprintf(stderr, "[events] event %d: opponent difficulty %d (strength %d for random opponents)\n", static_cast<std::int8_t>(ps2::ld8(info + 0x28u)), cf->difficulty, strength);
    }
    return true;
}

bool s1_drawing() { return g_s1_drawing || native::hud_layout::strip_s1(); }
bool yellow_drawing() { return g_yellow_drawing || native::hud_layout::strip_yellow(); }

// FlailerTextChunk::SetString(this, char *string) (its hook is modern_memory.cpp's, which asks here first): S1's box shows
// "S1", not its number 33 (tEventLeaf::Render prints the number with "%d" into its text object 0x16B7D629)
void s1_set_string(ps2::Cpu &c) {
    if (!g_render_number) return;
    // (H104) every new event: tEventLeaf::Render prints its number ("33".."61") -> its label ("E1".."A2")
    const std::uint32_t s = c.r[5].w[0];
    char number[4] = {};
    std::snprintf(number, sizeof number, "%d", g_render_number);
    if (!s || ps2::ld8(s) != static_cast<std::uint8_t>(number[0]) || ps2::ld8(s + 1u) != static_cast<std::uint8_t>(number[1]) || ps2::ld8(s + 2u) != 0) return;
    char label[8] = {};
    extra_label(g_render_number, label);  // its class and its count in it (the lead: "D3")
    for (std::uint32_t i = 0; i < 8u; ++i) ps2::st8(kS1String + i, static_cast<std::uint8_t>(label[i]));
    c.r[5].sd[0] = static_cast<std::int32_t>(kS1String);  // the game's SetString then takes "S<n>"
    // (H104) in the box's own font, FONT_EVENTNUMBERS (digits only): our "S" in its glyph table, made at the digits' size
    // (event_letters.cpp; the menus' font scaled up to their height was blurry, the lead)
    native::event_letters::install();
}

// RaceEventSpeech(Player *, DriverStats *): the announcer after an event ("you've unlocked races 2 and 3"). The game looks its line up by the
// event's number in tables of 32; an event of ours (33 ..) read what lies behind them (Hot Pursuit's 36 the Championship's line of event 2),
// and the Custom tree's events carry the game's own numbers 1 .. 31. No line was ever recorded for ours: silent (the lead 2026-12-28; D3)
bool race_event_speech(ps2::Cpu &) {
    if (!native::modern_mode::on()) return false;
    return static_cast<std::int16_t>(ps2::ld16(game::TheRaceEvent + 0x68u)) > kStockMax || g_custom_on;  // RaceEvent::nNumber
}

}  // namespace native::events

NFS_NATIVE(game::RaceEventSpeech_hook, "RaceEventSpeech", native::events::race_event_speech);
NFS_NATIVE(game::EventInfo_GetStatus_hook, "EventInfo::GetStatus", native::events::get_status);
NFS_NATIVE(game::tEventLeaf_Render_hook, "tEventLeaf::Render", native::events::leaf_render);
NFS_NATIVE(game::tEventLeaf_GetDefaultHPos_hook, "tEventLeaf::GetDefaultHPos", native::events::default_hpos);
NFS_NATIVE(game::tEventLeaf_GetDefaultVPos_hook, "tEventLeaf::GetDefaultVPos", native::events::default_vpos);
NFS_NATIVE(game::tEventTreeView_MaybeChangeLeaf_hook, "tEventTreeView::MaybeChangeLeaf", native::events::maybe_change_leaf);
NFS_NATIVE(game::LoaderEventTree_hook, "LoaderEventTree", native::events::loader_event_tree);
NFS_NATIVE(game::FrontendDatabase_GetEventTree_hook, "FrontendDatabase::GetEventTree", native::events::get_event_tree);
NFS_NATIVE(game::CopsOffModeSelect_Callback_hook, "CopsOffModeSelect::Callback", native::events::cops_off_event);
NFS_NATIVE(game::tEventLeaf_IsFogOfWarred_hook, "tEventLeaf::IsFogOfWarred", native::events::fog_of_war);
NFS_NATIVE(game::EventTree_SetRace_hook, "EventTree::SetRace", native::events::set_race);
NFS_NATIVE(game::EventTree_CalcStatePointers_hook, "EventTree::CalcStatePointers", native::events::calc_state_pointers);
NFS_NATIVE(game::FormatUnlockBlurbForCar_hook, "FormatUnlockBlurbForCar", native::events::unlock_blurb_car);
NFS_NATIVE(game::FormatUnlockBlurbForTrack_hook, "FormatUnlockBlurbForTrack", native::events::unlock_blurb_track);
NFS_NATIVE(game::tEventBlurb_RedrawActiveEvent_hook, "tEventBlurb::RedrawActiveEvent", native::events::redraw_blurb);
NFS_NATIVE(game::EventTrack_SetRace_hook, "EventTrack::SetRace", native::events::track_set_race);
NFS_NATIVE(game::RaceEvent_PostResults_hook, "RaceEvent::PostResults", native::events::post_results);
NFS_NATIVE(game::RaceEvent_IsThereAnotherRace_hook, "RaceEvent::IsThereAnotherRace", native::events::another_race);
NFS_NATIVE(game::RaceEvent_SetupNextRace_hook, "RaceEvent::SetupNextRace", native::events::setup_next_race);
NFS_NATIVE(game::RaceEvent_RacerEliminated_hook, "RaceEvent::RacerEliminated", native::events::racer_eliminated);
NFS_NATIVE(game::FrontendDatabase_IsMultiTrack_hook, "FrontendDatabase::IsMultiTrack", native::events::fred_multi_track);
NFS_NATIVE(game::EventInfo_GetRaceIndex_hook, "EventInfo::GetRaceIndex", native::events::info_race_index);
NFS_NATIVE(game::EventInfo_GetRaceCount_hook, "EventInfo::GetRaceCount", native::events::info_race_count);
NFS_NATIVE(game::RaceEvent_RestartRace_hook, "RaceEvent::RestartRace", native::events::restart_race);
NFS_NATIVE(game::RaceEvent_GetRaceIndex_hook, "RaceEvent::GetRaceIndex", native::events::event_race_index);
NFS_NATIVE(game::RaceEvent_GetRaceCount_hook, "RaceEvent::GetRaceCount", native::events::event_race_count);
