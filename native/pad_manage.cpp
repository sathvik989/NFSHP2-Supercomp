// The Controller page's "Manage" row (the lead, 2026-12-24, his Desk drawing: "New entry, Manage : Key/Pad , Keyboard. When set to
// Key/Pad both connected controller and keyboard act as player one, when set to keyboard (keybrd for short if it doesnt fit) only
// keyboard controls player 1 and the controller moves to player 2 (...). Only for Player 1 there will be that option.").
//
// The page (screen "Controller", class JoystickPreConfig; FRONTEND.md) has six rows: Player 1's Configuration / Calibration /
// Vibration (MENUITEM_1..3, y 71 / 107 / 144, a row every 37), Player 2's (MENUITEM_4..6 from y 219); between them a dark band
// (a BOTTOM_MASK 37 high at y 173). Ours is a seventh: copies of the Vibration row's objects (its text, its highlight mask, its
// two arrows and its value) one row lower (y 181, in the band - the band then a bar as the others'), linked into the screen's
// list before FlailerMenu::FlailerMenu looks for its items (MENUITEM_7, so it is found), and in the menu's list moved after
// item 3 the first time the page's handler runs, so Up / Down reach it between Vibration and Player 2.
// Left / Right / Cross on it: Key/Pad <-> Keyboard - host/window.cpp's ps2_set_pad_manage now, settings.ini's PS2_PAD_MANAGE
// for the next start (settings_menu.cpp keeps the file). The game's handler sees no message of our row.
// Modern mode only.

#include "pad_manage.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "settings_menu.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/os.hpp"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef PS2_PLATFORM_PS5
static void (*const ps2_set_pad_manage)(int) = nullptr;  // (the console has no keyboard to manage)
#else
extern "C" __attribute__((weak)) void ps2_set_pad_manage(int mode);  // host/window.cpp
#endif

namespace native::pad_manage {

namespace {

constexpr std::uint32_t name_hash(const char *s) {  // bStringHash
    std::uint32_t h = 0xFFFFFFFFu;
    for (; *s; ++s) h = h * 33u + static_cast<std::uint8_t>(*s);
    return h;
}
// (the screen's own name hashes: the value's name is longer than the 23 letters its Name field keeps)
constexpr std::uint32_t kItem3 = 0x52E039F5u, kMask3 = 0x72DF3492u, kLeft1 = 0x7BCD6704u, kRight1 = 0x7C51B6D7u, kValue1 = 0x3FABC377u;
constexpr std::uint32_t kBottomMask = 0xAA5D7D3Fu;
constexpr std::uint32_t kItem = name_hash("MENUITEM_7");
static_assert(name_hash("MENUITEM_3") == kItem3 && name_hash("MI_3_MASK") == kMask3 && name_hash("BOTTOM_MASK") == kBottomMask);
constexpr float kRow = 37.0f;
// our objects (the reserve): the text, its mask, the two arrows, the value
constexpr std::uint32_t kBlock = native::modern_memory::kPadManage;
constexpr std::uint32_t kText = kBlock, kMask = kBlock + 0x100u, kLeft = kBlock + 0x200u, kRight = kBlock + 0x300u, kValue = kBlock + 0x400u;
static_assert(kValue + 0x100u <= native::modern_memory::kPadManage + native::modern_memory::kPadManageSize);
constexpr const char *kWords[2] = {"Key/Pad", "Keyboard"};
// (the lead: "the text doesnt have that zoom animation") the row's words by language id, as the game's rows: the page's zoom
// (tHighlightAnimation::Animate -> CopyFlailerText) copies a text's LanguageID and only 4 letters of its own String
constexpr std::uint32_t kLabelId = 0x7F110000u, kValueId = 0x7F110001u;  // (+0 Key/Pad, +1 Keyboard)
constexpr std::uint32_t kStrings = kBlock + 0x500u;                      // 3 x 0x20: "Manage", "Key/Pad", "Keyboard"
static_assert(kStrings + 0x60u <= native::modern_memory::kPadManage + native::modern_memory::kPadManageSize);
constexpr std::uint32_t kValueName = name_hash("PAD_MANAGE_VALUE");
// JoystickPreConfig (the page's object, the handler's this): mHighlightAnimation +160 (the selected row's text zoom), the
// value's zoom +192 (tHighlightAnimation: CurrentMenuItem +4)
constexpr std::uint32_t kItemZoom = 160u, kValueZoom = 192u;

int g_mode = -1;            // 0 Key/Pad, 1 Keyboard
std::uint32_t g_menu = 0;   // the page's FlailerMenu (its constructor's this), until our item is moved in it
std::uint32_t g_node = 0;   // our FlailerMenuItem while the page is up (its State's bit 0: available - MoveToNextItem skips the others)
bool g_inside = false;      // our own call of the page's handler
bool g_selected = false;    // our row selected (the page's text zoom on it)
std::uint32_t g_band = 0;   // the band's BOTTOM_MASK and its ScaleY as loaded
float g_band_sy = 0;
std::uint32_t g_help = 0;   // the page's help bar (SCROLLING_TEXT), written while our row is selected (the lead 2026-12-25: it had no line)
constexpr std::uint32_t kScrollingText = 0x75980CF0u;
constexpr const char *kHelp = "Key/Pad: keyboard and controller are both Player 1. Keyboard: the keyboard is Player 1, the controller Player 2.";

int mode() {
    if (g_mode < 0) g_mode = ps2::os::env("PS2_PAD_MANAGE") == "keyboard" ? 1 : 0;
    return g_mode;
}

void copy_bytes(std::uint32_t to, std::uint32_t from, std::uint32_t n) {
    for (std::uint32_t k = 0; k < n; ++k) ps2::st8(to + k, guest::rd<std::uint8_t>(from + k));
}

// a copy of object `from` (size bytes) at `to`, renamed, in `group`, a row lower, appended to the screen's list (as
// track_editor_menu.cpp's clone)
void clone(std::uint32_t screen, std::uint32_t from, std::uint32_t size, std::uint32_t to, const char *name, std::uint32_t group) {
    copy_bytes(to, from, size);
    ps2::st32(to + 0x08, name_hash(name));
    for (std::uint32_t k = 0; k < 24; ++k) ps2::st8(to + 0x10 + k, k < std::strlen(name) ? static_cast<std::uint8_t>(name[k]) : 0);
    ps2::st32(to + 0x0C, group);
    ps2::st32(to + 0x2C, 0);  // pFlailerStrip: its own, made when it is first drawn
    ps2::st8(to + 0x2B, 1);   // DirtyFlag
    ps2::st32(to + 0x34, std::bit_cast<std::uint32_t>(guest::rd<float>(from + 0x34) + kRow));  // TopLeftY
    const std::uint32_t head = screen + 0x20, last = guest::rd<std::uint32_t>(head + 4);
    ps2::st32(to, head), ps2::st32(to + 4, last);
    ps2::st32(last, to), ps2::st32(head + 4, to);
    ps2::st16(screen + 0x1C, static_cast<std::uint16_t>(guest::rd<std::int16_t>(screen + 0x1C) + 1));  // NumObjects
}

void set_language(std::uint32_t text, std::uint32_t id) {
    ps2::st32(text + 0x60, id);
    ps2::st8(text + 0x2B, 1);  // DirtyFlag
}
void set_visible(std::uint32_t o, bool on) {
    ps2::st8(o + 0x29, on ? 1 : 0);
    ps2::st8(o + 0x2B, 1);
}
void zoom(ps2::Cpu &c, std::uint32_t animation, std::uint32_t item) {  // tHighlightAnimation::SetCurrentMenuItem (its timer started)
    const ps2::Cpu saved = c;
    ps2::NoUnwind hold;
    c.r[4].sd[0] = static_cast<std::int32_t>(animation), c.r[5].sd[0] = static_cast<std::int32_t>(item);
    ps2::call(c, game::tHighlightAnimation_SetCurrentMenuItem, 32);
    c = saved;
}

// a text object's own words (LanguageID 0: the String is drawn)
void set_words(std::uint32_t text, const char *words) {
    const std::uint32_t room = guest::rd<std::uint32_t>(text + 0x54), size = static_cast<std::uint32_t>(std::strlen(words));
    for (std::uint32_t k = 0; k < room && 0x64 + k < 0x100; ++k) ps2::st8(text + 0x64 + k, k < size ? static_cast<std::uint8_t>(words[k]) : 0);
    ps2::st32(text + 0x60, 0);
    ps2::st8(text + 0x2B, 1);  // DirtyFlag
}

std::uint32_t find_screen(ps2::Cpu &c, std::uint32_t hash) {
    const ps2::Cpu saved = c;
    ps2::NoUnwind hold;
    c.r[4].sd[0] = static_cast<std::int32_t>(hash);
    ps2::call(c, game::FindFlailerScreen, 32);
    const std::uint32_t screen = c.r[2].w[0];
    c = saved;
    return screen;
}

// our item moved after item 3 in the menu's list (a bTList: its head node at the menu's +0; a node's Next +0, Prev +4)
void move_item() {
    const std::uint32_t head = g_menu;
    g_menu = 0;
    {
        std::string list;
        for (std::uint32_t n = guest::rd<std::uint32_t>(head), k = 0; n && n != head && k < 32; n = guest::rd<std::uint32_t>(n), ++k) {
            char one[48];
            std::snprintf(one, sizeof one, " %08X/%X", guest::rd<std::uint32_t>(n + 0x0C), guest::rd<std::uint32_t>(n + 0x08));
            list += one;
        }
        std::fprintf(stderr, "[pads] the Controller page's menu %08X (items %u):%s\n", head, guest::rd<std::uint32_t>(head + 0x1C), list.c_str());
    }
    std::uint32_t ours = 0, third = 0;
    for (std::uint32_t n = guest::rd<std::uint32_t>(head), k = 0; n && n != head && k < 32; n = guest::rd<std::uint32_t>(n), ++k) {
        const std::uint32_t h = guest::rd<std::uint32_t>(n + 0x0C);  // FlailerMenuItem::ItemHash
        if (h == kItem) ours = n;
        if (h == kItem3) third = n;
    }
    if (!ours) return;
    g_node = ours;
    if (!third || guest::rd<std::uint32_t>(third) == ours) return;
    const std::uint32_t op = guest::rd<std::uint32_t>(ours + 4), on = guest::rd<std::uint32_t>(ours);
    ps2::st32(op, on), ps2::st32(on + 4, op);  // out
    const std::uint32_t after = guest::rd<std::uint32_t>(third);
    ps2::st32(ours, after), ps2::st32(ours + 4, third);  // in after item 3
    ps2::st32(after + 4, ours), ps2::st32(third, ours);
}

void choose(int m) {
    g_mode = m;
    set_language(kValue, kValueId + static_cast<std::uint32_t>(m));
    if (ps2_set_pad_manage) ps2_set_pad_manage(m);
    native::settings_menu::set_value("PS2_PAD_MANAGE", m ? "keyboard" : "keypad");
    std::fprintf(stderr, "[pads] Manage: %s\n", kWords[m]);
}

}  // namespace

void menu_ctor(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return;
    const std::uint32_t parent = c.r[5].w[0];
    if (!parent) return;
    const std::uint32_t screen = find_screen(c, guest::rd<std::uint32_t>(parent + 0x14));  // FlailerScreen::ScreenHash
    if (!screen) return;
    const std::uint32_t head = screen + 0x20;
    std::uint32_t text = 0, mask = 0, left = 0, right = 0, value = 0, band = 0;
    bool there = false;
    for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n) {
        const std::uint32_t h = guest::rd<std::uint32_t>(o + 0x08);
        there = there || h == kItem;
        if (h == kItem3) text = o;
        if (h == kMask3) mask = o;
        if (h == kLeft1) left = o;
        if (h == kRight1) right = o;
        if (h == kValue1) value = o;
        if (h == kBottomMask && guest::rd<float>(o + 0x3C) > 2.0f && guest::rd<float>(o + 0x34) < 200.0f) band = o;  // (the 37-high one at y 173)
        if (h == kScrollingText) g_help = o;
    }
    if (!value) return;  // not the Controller page
    g_menu = c.r[4].w[0], g_node = 0, g_selected = false;
    if (!there) {
        if (!text || !mask || !left || !right) {
            std::fprintf(stderr, "[pads] the Controller page is not as expected (text %08X mask %08X arrows %08X %08X): no Manage row\n", text, mask, left, right);
            g_menu = 0;
            return;
        }
        const std::uint32_t group = name_hash("MENUITEM_7_GROUP");
        clone(screen, text, 0x64, kText, "MENUITEM_7", group);
        ps2::st32(kText + 0x54, 24);
        set_words(kText, "Manage");
        set_language(kText, kLabelId);
        clone(screen, mask, 0x90, kMask, "MI_7_MASK", group);
        clone(screen, left, 0x90, kLeft, "LEFT_ARROW_7", group);
        clone(screen, right, 0x90, kRight, "RIGHT_ARROW_7", group);
        clone(screen, value, 0x64, kValue, "PAD_MANAGE_VALUE", group);
        ps2::st32(kValue + 0x54, 12);
        set_visible(kLeft, false), set_visible(kRight, false);  // (shown while the row is selected, as the game's Vibration arrows)
        if (band) {  // the band under Vibration: a bar as the others' (0.625 high), our row below it
            g_band = band, g_band_sy = guest::rd<float>(band + 0x3C);
            ps2::st32(band + 0x3C, std::bit_cast<std::uint32_t>(0.625f)), ps2::st8(band + 0x2B, 1);
        }
        std::fprintf(stderr, "[pads] the Controller page's Manage row added (screen %08X)\n", screen);
    }
    set_language(kValue, kValueId + static_cast<std::uint32_t>(mode()));
}

std::uint32_t text(std::uint32_t id) {
    if (id < kLabelId || id > kValueId + 1u) return 0;
    static const char *const kAll[3] = {"Manage", kWords[0], kWords[1]};
    const std::uint32_t at = kStrings + (id - kLabelId) * 0x20u;
    for (std::uint32_t k = 0; k < 0x20u; ++k) {
        const char ch = k < std::strlen(kAll[id - kLabelId]) ? kAll[id - kLabelId][k] : 0;
        ps2::st8(at + k, static_cast<std::uint8_t>(ch));
    }
    return at;
}

bool event(ps2::Cpu &c) {
    if (g_inside || !native::modern_mode::on()) return false;
    if (g_menu) move_item();
    if (g_node && guest::rd<std::uint32_t>(g_node + 0x0C) == kItem) ps2::st32(g_node + 0x08, guest::rd<std::uint32_t>(g_node + 0x08) | 1u);
    const std::uint32_t msg = c.r[5].w[0], data = c.r[6].w[0];
    const std::uint32_t self = c.r[4].w[0];
    if (data && guest::rd<std::uint32_t>(data) == kItem && (msg == 6u || msg == 7u || msg == 1u)) {  // MENUITEM_PAD_LEFT / RIGHT, SELECT
        choose(1 - mode());
        zoom(c, self + kValueZoom, kValueName);  // (the value's zoom, as ToggleVibration's ForceStart)
        ps2::st32(data + 0x0Cu, msg == 6u ? 1u : 2u);  // Noise (as a value row's)
        return true;
    }
    // the game's handler (our own call of it), then our row as the game's highlight left it: the text's zoom is the game's
    // (+160 set to our item), the arrows and the value's zoom ours - as it does for Vibration
    {
        const ps2::Reg128 ra = c.r[31];
        ps2::NoUnwind hold;
        g_inside = true;
        ps2::call(c, game::JoystickPreConfig_HandleEvent, 32);
        g_inside = false;
        c.r[31] = ra;
    }
    const bool ours = guest::rd<std::uint32_t>(self + kItemZoom + 4u) == kItem;
    if (ours != g_selected) {
        g_selected = ours;
        set_visible(kLeft, ours), set_visible(kRight, ours);
        if (ours) zoom(c, self + kValueZoom, kValueName);
        if (ours && g_help) {  // (the game writes the bar's line for its own rows as they are reached; ours had none)
            static bool told = false;
            if (!told) told = true, std::fprintf(stderr, "[pads] the help bar %08X: room for %u letters\n", g_help, guest::rd<std::uint32_t>(g_help + 0x54));
            set_words(g_help, kHelp);
        }
    }
    return true;
}

}  // namespace native::pad_manage

NFS_NATIVE(game::JoystickPreConfig_HandleEvent_hook, "JoystickPreConfig::HandleEvent", native::pad_manage::event);
