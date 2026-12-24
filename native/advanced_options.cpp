// A row's advanced options (SETTINGS_MENU_PLAN.md "Advanced = THE GAME'S POPUP BOX"; the lead, 2026-12-19: "complete the
// advanced option (pressing square on the highlighted option) feature" and "the same as the Save/Load screen"). THE RULE: only
// the game's own screens, widgets, fonts and colours.
// - The panel IS the game's: Options -> Save/Load's "Phils Load Save" screen (9829BFAB: POPUP_LINE_1 the title in the big
//   italic font with the red line under it, MENUITEM_1..3 the rows, SELECTLAP_BG / SELECTLAP_LOWERBAR its box; LoadSaveWrapper
//   its code), pushed over the parent screen with the game's own ChangeToScreen(name, push) as Options does for Save/Load. While
//   it is ours: the title is the row's name (the game's own words: "Audio Mode" 0x1ADB7), the rows our lines in the style of
//   "Autosave off" ("Music Surround on"), the unused rows taken out (GrayMenuItem 2) and the box one row shorter for each.
//   Cross / Left / Right change the highlighted line (as the game's Autosave), Triangle goes back (the game's back stack),
//   Circle the game's Help panel (the screen's HelpMenuItems: ours while it is ours). Everything is put back as it was when it
//   is left, so the game's own Save/Load is untouched.
// - The parent's Help panel gets a Square line ("\x88": the game's Square glyph in its button font, as "\x88 View car"). (Not in
//   the help bar: its scrolling text draws a glyph as a sliver - the game puts none there.)
// - The table (kPages): a page = the parent screen, its row, the title, the lines (name, the two values, get / set, the Help
//   panel's sentence). A new row's advanced options are one entry here plus one call of parent_event in its screen's hook.
// Front end only (the pause menu's screens have no such panel), Original and Modern where the settings pages are (wanted()).

#include "advanced_options.hpp"

#include "audio/surround.hpp"
#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "save_file.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace native::advanced {
namespace {

// --- the table ----------------------------------------------------------------------------------------------------------
struct Line {
    const char *name;           // Title Case, as the game's rows
    const char *on, *off;       // the values as the game writes "Autosave off" / "Autosave on"
    bool (*get)();
    void (*set)(bool);
    const char *(*help)();      // the Help panel's sentence for it (may depend on the moment)
};
struct Page {
    std::uint32_t screen, row;  // the parent screen (its Flailer hash) and the row's item
    std::uint32_t title;        // the game's language id for the panel's title
    std::uint32_t adjust;       // the game's Help line for Left / Right on that screen
    const char *square;         // the parent's Help panel line for Square
    const char *back;           // the panel's Help line for Triangle
    std::vector<Line> lines;    // 1 .. 3 (the panel's rows)
};

const char *music_help() {
    return native::audio::surround_layout() ? "Spreads the songs into the surround speakers." : "Works only with surround speakers.";
}

constexpr std::uint32_t kAudioScreen = 0xE116761Cu, kAudioModeRow = 0x52E039FAu;
const std::vector<Page> kPages = {
    {kAudioScreen, kAudioModeRow, 0x1ADB7u /* "Audio Mode" */, 0xC353Du /* "Adjust Audio setting" */,
     "\x88 More Audio Mode settings", "\x87 Back to Audio Menu",
     {{"Music Surround", "on", "off", native::audio::music_surround, native::audio::set_music_surround, music_help}}},
};

// --- the game's side ----------------------------------------------------------------------------------------------------
constexpr std::uint32_t kPanel = 0x9829BFABu;  // "Phils Load Save"
constexpr std::uint32_t kBase = 0x7F0A1000u;   // our language ids: + line (0..2, or 8..10) the rows, + 0x10 .. the Help lines
constexpr std::uint32_t kBlock = native::modern_memory::kAdvanced, kSlot = 0x40u;  // the strings: one slot an id (0x20 of them)
constexpr std::uint32_t kPanelHelp = kBlock + 0xC00u, kParentHelp = kBlock + 0xC40u, kName = kBlock + 0xD00u;  // HelpMenuItems (8 ints each a page)
constexpr float kRowStep = 32.5f;  // the panel's rows: 172, 204, 237

bool wanted() { return native::modern_mode::on() || native::save_file::on(); }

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
std::uint32_t hash(const char *s) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (; *s; ++s) h = h * 33u + static_cast<std::uint8_t>(*s);
    return h;
}
std::uint32_t item(int k) { return hash(("MENUITEM_" + std::to_string(k + 1)).c_str()); }
float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }
void stf(std::uint32_t a, float f) { std::uint32_t w; std::memcpy(&w, &f, 4); ps2::st32(a, w); }
void put(std::uint32_t at, const std::string &s, std::size_t room) {
    for (std::size_t i = 0; i < room; ++i) ps2::st8(at + static_cast<std::uint32_t>(i), i < s.size() && i + 1 < room ? static_cast<std::uint8_t>(s[i]) : 0);
}
// the current screen's FlailerScreenConfig (CurrentMenuSystem->CurrentScreen +0x19C -> FlailerScreenNode::Config +0x10)
std::uint32_t current_config() {
    const std::uint32_t menu = ps2::ld32(game::CurrentMenuSystem);
    const std::uint32_t node = menu ? ps2::ld32(menu + 0x19Cu) : 0u;
    return node ? ps2::ld32(node + 0x10u) : 0u;
}
template <class F> void each_object(std::uint32_t screen, F f) {
    const std::uint32_t head = screen + 0x20;
    for (std::uint32_t o = ps2::ld32(head), n = 0; o && o != head && n < 1024; n++) {
        const std::uint32_t next = ps2::ld32(o);
        f(o);
        o = next;
    }
}
std::uint32_t object(ps2::Cpu &c, const char *name) {  // a loaded object of the panel by its name (+0x10 Name[24])
    const std::uint32_t screen = call(c, game::FindFlailerScreen, {kPanel});
    std::uint32_t found = 0;
    if (screen) each_object(screen, [&](std::uint32_t o) {
        char s[24] = {};
        for (std::uint32_t k = 0; k < 23; ++k) s[k] = static_cast<char>(ps2::ld8(o + 0x10 + k));
        if (!found && std::strcmp(s, name) == 0) found = o;
    });
    return found;
}

const Page *g_page = nullptr;  // the panel is ours (this page)
const Page *g_last = &kPages[0];  // (the texts' page)
bool g_dressed = false;
std::uint32_t g_row_id[3];  // each row's language id now: its text is read once at SetLanguageID (which skips the same id), so a new value takes the other one
struct Kept {
    std::uint32_t title_lang, item_lang[3], help, config, bg, bar;
    float bg_sy, bar_y;
} g_kept{};

bool upper_case(ps2::Cpu &c) {  // the game's "Autosave off" in capitals? Then ours too
    static int upper = -1;
    if (upper < 0) {
        const std::uint32_t s = call(c, game::GetTranslatedString, {0x249F2u});
        upper = s != 0;
        for (std::uint32_t i = 0; s && i < 0x40; ++i) {
            const char ch = static_cast<char>(ps2::ld8(s + i));
            if (!ch) break;
            upper = upper && !std::islower(static_cast<unsigned char>(ch));
        }
    }
    return upper == 1;
}
std::uint32_t word(ps2::Cpu &c, std::uint32_t id, std::string s) {
    if (upper_case(c) && id - kBase < 0x10u)
        for (char &ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    const std::uint32_t at = kBlock + (id - kBase) * kSlot;
    put(at, s, kSlot);
    return at;
}

void dress(ps2::Cpu &c) {
    const Page &p = *g_page;
    const int n = static_cast<int>(p.lines.size());
    const std::uint32_t title = object(c, "POPUP_LINE_1");
    g_kept.title_lang = title ? ps2::ld32(title + 0x60u) : 0u;
    for (int k = 0; k < 3; ++k) {
        const std::uint32_t o = object(c, ("MENUITEM_" + std::to_string(k + 1)).c_str());
        g_kept.item_lang[k] = o ? ps2::ld32(o + 0x60u) : 0u;
    }
    call(c, game::FlailerSetLanguageID, {kPanel, hash("POPUP_LINE_1"), p.title});
    for (int k = 0; k < 3; ++k) {
        g_row_id[k] = kBase + static_cast<std::uint32_t>(k);
        if (k < n) call(c, game::FlailerSetLanguageID, {kPanel, item(k), g_row_id[k]});
        else call(c, game::GrayMenuItem, {item(k), 2u, kPanel});
    }
    // the box one row shorter for each row not used (the background's ScaleY is of its 16-pixel texture)
    g_kept.bg = object(c, "SELECTLAP_BG"), g_kept.bar = object(c, "SELECTLAP_LOWERBAR");
    const float less = static_cast<float>(3 - n) * kRowStep;
    if (g_kept.bg) g_kept.bg_sy = ldf(g_kept.bg + 0x3Cu), stf(g_kept.bg + 0x3Cu, g_kept.bg_sy - less / 16.0f), ps2::st8(g_kept.bg + 0x2Bu, 1);
    if (g_kept.bar) g_kept.bar_y = ldf(g_kept.bar + 0x34u), stf(g_kept.bar + 0x34u, g_kept.bar_y - less), ps2::st8(g_kept.bar + 0x2Bu, 1);
    // the Help panel: our lines while it is ours
    g_kept.config = current_config();
    if (g_kept.config && ps2::ld32(g_kept.config + 0x14u) == kPanel) {
        g_kept.help = ps2::ld32(g_kept.config + 0x34u);
        std::uint32_t at = kPanelHelp;
        ps2::st32(at, p.adjust), at += 4;
        for (int k = 0; k < n; ++k) ps2::st32(at, kBase + 0x10u + static_cast<std::uint32_t>(k)), at += 4;
        ps2::st32(at, kBase + 0x18u), at += 4;  // back
        ps2::st32(at, 0);
        ps2::st32(g_kept.config + 0x34u, kPanelHelp);
    } else {
        g_kept.config = 0;
    }
    g_dressed = true;
}

void undress(ps2::Cpu &c) {
    if (!g_dressed) return;
    g_dressed = false;
    call(c, game::FlailerSetLanguageID, {kPanel, hash("POPUP_LINE_1"), g_kept.title_lang});
    for (int k = 0; k < 3; ++k) {
        call(c, game::GrayMenuItem, {item(k), 1u, kPanel});
        call(c, game::FlailerSetLanguageID, {kPanel, item(k), g_kept.item_lang[k]});
    }
    if (g_kept.bg) stf(g_kept.bg + 0x3Cu, g_kept.bg_sy), ps2::st8(g_kept.bg + 0x2Bu, 1);
    if (g_kept.bar) stf(g_kept.bar + 0x34u, g_kept.bar_y), ps2::st8(g_kept.bar + 0x2Bu, 1);
    if (g_kept.config && ps2::ld32(g_kept.config + 0x34u) == kPanelHelp) ps2::st32(g_kept.config + 0x34u, g_kept.help);
    std::fprintf(stderr, "[advanced] the Memory Card panel is the game's again\n");
}

// the parent's Help panel: its own lines with ours for Square before the last (its "Back to ..."), once
void parent_help(const Page &p, std::size_t index) {
    const std::uint32_t config = current_config();
    if (!config || ps2::ld32(config + 0x14u) != p.screen) return;
    const std::uint32_t ours = kParentHelp + static_cast<std::uint32_t>(index) * 0x20u, theirs = ps2::ld32(config + 0x34u);
    if (theirs == ours) return;
    std::uint32_t items[8] = {}, n = 0;
    while (theirs && n < 7 && ps2::ld32(theirs + 4u * n)) items[n] = ps2::ld32(theirs + 4u * n), ++n;
    const std::uint32_t at = n ? n - 1 : 0;
    for (std::uint32_t k = n; k > at; --k) items[k] = items[k - 1];
    items[at] = kBase + 0x19u + static_cast<std::uint32_t>(index);  // (up to 7 pages)
    for (std::uint32_t k = 0; k < 8; ++k) ps2::st32(ours + 4u * k, k <= n ? items[k] : 0u);
    ps2::st32(config + 0x34u, ours);
    std::fprintf(stderr, "[advanced] the %08X screen's Help panel: %u lines + the Square line\n", p.screen, n);
}

// the parent leaves as the game's screens do: its exit animation (OptionsScreenBase +0x5C mExitScreenAnimation) changes to the
// panel's screen at its next tick, from the game's own code (tExitScreenAnimation::HandleMessages -> ChangeToScreen(target, push));
// ours has no groups (the parent's items stay where they are, as Options' do for Save/Load) and no time. bMalloc'd as the game's:
// the parent's destructor deletes it. (ChangeToScreen called from here instead ended the run: "missing code at 0x00330000")
bool open(ps2::Cpu &c, const Page &p) {
    const std::uint32_t self = c.r[4].w[0];
    if (!call(c, game::FindFlailerScreen, {kPanel}) || ps2::ld32(self + 0x5Cu)) return false;  // (not loaded: not the front end; or leaving)
    put(kName, "Phils Load Save", 0x20);
    const std::uint32_t anim = call(c, game::bMalloc, {0x1Cu, kName, 0u, 0x10u});
    if (!anim) return false;
    const std::uint32_t now = ps2::ld32(game::RealTimer);
    ps2::st32(anim + 0x00u, ps2::ld32(self));                                // ScreenHash
    ps2::st32(anim + 0x04u, anim + 0x04u), ps2::st32(anim + 0x08u, anim + 0x04u);  // Groups: none
    ps2::st32(anim + 0x0Cu, now ? now : 1u);                                 // TimeStarted (0: never finished)
    ps2::st32(anim + 0x10u, 0u);                                             // TotalTime
    ps2::st32(anim + 0x14u, kName), ps2::st32(anim + 0x18u, 1u);             // TargetScreen, Push
    ps2::st32(self + 0x5Cu, anim);
    g_page = &p, g_last = &p;
    std::fprintf(stderr, "[advanced] %08X row %08X: its advanced options (%zu line%s)\n", p.screen, p.row, p.lines.size(), p.lines.size() == 1 ? "" : "s");
    return true;
}

}  // namespace

bool parent_event(ps2::Cpu &c, std::uint32_t screen_hash) {
    if (!wanted()) return false;
    if (g_page) undress(c), g_page = nullptr;  // (the parent has events again: the panel was left, or never came)
    const std::uint32_t msg = c.r[5].w[0], data = c.r[6].w[0];
    for (std::size_t i = 0; i < kPages.size(); ++i) {
        const Page &p = kPages[i];
        if (p.screen != screen_hash) continue;
        parent_help(p, i);
        if (msg == 10u && data && ps2::ld32(data) == p.row) return open(c, p);  // MENUITEM_SQUARE on the row
    }
    return false;
}

int panel_event(ps2::Cpu &c) {
    if (!g_page) {
        if (g_dressed) undress(c);
        return -1;
    }
    const std::uint32_t msg = c.r[5].w[0], data = c.r[6].w[0];
    if (!g_dressed) dress(c);
    if (msg == 1u || msg == 6u || msg == 7u) {  // Cross / Left / Right: the line's value, as the game's Autosave
        const int k = data ? static_cast<int>(ps2::ld32(data) - item(0)) : -1;
        if (k < 0 || k >= static_cast<int>(g_page->lines.size())) return 1;
        const Line &l = g_page->lines[static_cast<std::size_t>(k)];
        l.set(!l.get());
        g_row_id[k] ^= 8u;
        call(c, game::FlailerSetLanguageID, {kPanel, item(k), g_row_id[k]});
        ps2::st32(data + 0x0Cu, msg == 6u ? 1u : 2u);  // Noise (FE_SOUND_MENU_LEFT / RIGHT)
        std::fprintf(stderr, "[advanced] %s %s\n", l.name, l.get() ? l.on : l.off);
        return 1;
    }
    if (msg == 10u || msg == 15u || msg == 16u) return 1;  // (Square, L1 / R1: the save slots' in the game's own panel)
    if (msg == 17u) {  // SCREEN_BACK_BUTTON: the game goes back itself
        undress(c), g_page = nullptr;
        return 0;
    }
    return 0;
}

std::uint32_t text(ps2::Cpu &c, std::uint32_t id) {
    if (id < kBase || id >= kBase + 0x20u) return 0;
    const Page &p = *g_last;
    const std::uint32_t k = id - kBase;
    if (k < 3 || (k >= 8 && k < 11)) {
        if (k % 8 >= p.lines.size()) return 0;
        const Line &l = p.lines[k % 8];
        return word(c, id, std::string(l.name) + " " + (l.get() ? l.on : l.off));
    }
    if (k >= 0x10 && k < 0x13) return k - 0x10 < p.lines.size() ? word(c, id, p.lines[k - 0x10].help()) : 0u;
    if (k == 0x18) return word(c, id, p.back);
    if (k >= 0x19 && k - 0x19 < kPages.size()) return word(c, id, kPages[k - 0x19].square);
    return 0;
}

}  // namespace native::advanced
