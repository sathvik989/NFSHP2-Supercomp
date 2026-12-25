// "TRACK EDITOR" on the main menu (the lead, 2026-11-17: an entry under Hot Pursuit, World Racing, Options that loads
// straight into the race he edits in: Palm City Island II reversed - track 67 - in the Pagani Zonda C12S). Modern mode.
//
// The main menu (screen 0xAE0F8AA1, NewMainMenu) is three text objects MENUITEM_1..3 with a highlight mask each
// (MI_n_MASK, same group as its item) and a bar under each (BOTTOM_MASK), 55 GS pixels apart. The game's own menu is
// built from the screen's objects: FlailerMenu::FlailerMenu looks up the text objects "MENUITEM_%d" (0..15), and
// NewMainMenu's SelectionSet takes the masks MenuitemMasks[5] - five, of which the screen has three. So a fourth item is
// copies of MENUITEM_3, MI_3_MASK and the last BOTTOM_MASK (our memory: kMenuObjects), named / hashed as item 4, one row
// lower, their own group, their own (empty) FlailerStrip, linked into the screen's object list just before the menu is
// built (the FlailerMenu constructor's hook): the game then moves onto it and highlights it as any other item. Picked
// (NewMainMenu::Callback, MENUITEM_SELECT with MENUITEM_4's hash) it opens the game's track select for a free run in
// the red 360 Spider (2026-12-16, the lead; the Zonda from 2026-12-12; before: straight into track 67 reversed), and the race
// starts on the track chosen there. STUDIO (H159, the lead 2026-12-16: "put it under Track Editor in the main menu, same
// thing"), the item under it, does the same without the editor's session: a free run to look at the lighting in.

#include "lan_menu.hpp"
#include "release_build.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "new_tracks.hpp"
#include "events.hpp"
#include "photo_mode.hpp"
#include "pad_manage.hpp"
#include "player_names.hpp"
#include "studio_cam.hpp"
#include "test_maps.hpp"
#include "settings_menu.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace native {
bool rt_traced_live();  // (gpu_renderer.hpp) ray tracing on and live now
}

namespace native::track_editor_menu {
bool night_blocked();  // (below: Palm City Night chosen without ray tracing - no race)

namespace {

constexpr std::uint32_t kMainMenu = 0xAE0F8AA1u;  // the main menu's screen hash
constexpr std::uint32_t kItem3 = 0x52E039F5u, kItem4 = 0x52E039F6u;  // bStringHash("MENUITEM_3" / "MENUITEM_4")
constexpr std::uint32_t kMask3 = 0x72DF3492u, kMask4 = 0x75345D33u;  // MI_3_MASK / MI_4_MASK (MenuitemMasks[2] / [3])
constexpr std::uint32_t kBottomMask = 0xAA5D7D3Fu;                   // BOTTOM_MASK
constexpr float kRow = 55.0f;                                        // the items' spacing (GS pixels)
constexpr std::uint32_t kText = native::modern_memory::kMenuObjects, kMaskCopy = kText + 0x100, kBarCopy = kText + 0x200;
// the fifth, STUDIO (H159), copies of the fourth's
constexpr std::uint32_t kItem5 = 0x52E039F7u, kMask5 = 0x778985D4u;  // bStringHash("MENUITEM_5" / "MI_5_MASK") (MenuitemMasks[4])
constexpr std::uint32_t kText5 = kText + 0x300, kMaskCopy5 = kText + 0x400, kBarCopy5 = kText + 0x500;
static_assert(kBarCopy5 + 0x90 <= native::modern_memory::kMenuObjects + native::modern_memory::kMenuObjectsSize);
// (2026-11-24, the event creator: "CUSTOM EVENTS", the Custom tree of events.cpp) the sixth, copies of the fifth's. The game's
// SelectionSet takes five masks (MenuitemMasks[5]): this one's is shown and hidden here (show_mask6)
constexpr std::uint32_t kItem6 = 0x52E039F8u;  // bStringHash("MENUITEM_6")
constexpr std::uint32_t kText6 = native::modern_memory::kMenuObjects6, kMaskCopy6 = kText6 + 0x100, kBarCopy6 = kText6 + 0x200;
static_assert(kBarCopy6 + 0x90 <= native::modern_memory::kMenuObjects6 + native::modern_memory::kMenuObjects6Size);

// THE PAGES (the lead, 2026-12-19: "Extras", "Exit"). Modern's main menu: Hot Pursuit, World Racing, Options, Custom Events (when there are any),
// Extras, Exit. Extras is the same screen built again as a second page - Track Editor, Studio, Test Map 1 / 2 / 3 - with the OPTIONS movie behind:
// the game's three items carry our words there (LanguageID 0 + the String; their own LanguageIDs back on the main page), rows 4 - 6 are our copies
// with the page's words, a row the page has no use for hidden and renamed so the menu does not find it. The screen is changed by the game itself
// (the pick goes on as OPTIONS with the screen's name swapped for the main menu's own); Back on Extras: the main menu's name pushed on the back
// stack, which the game then pops. A test map (test_maps.hpp) starts at once: FrontendDatabase::StartRace on its track.
enum class Page { main, extras };
enum class Act { none, game, custom, extras, exit, editor, studio, map1, map2, map3, map4 };
struct Row {
    Act act;
    const char *words, *blurb;
};
Page g_page = Page::main;
int g_stand = 0;               // the item to stand on when the screen is next built (1 ..; 0: the game's own choice)
std::uint32_t g_item[3] = {};  // the game's three text objects in the screen as loaded
std::uint32_t g_mask[3] = {}, g_bar[3] = {};  // their masks (MI_n_MASK) and the bars under them (BOTTOM_MASK, from the top)
std::uint32_t g_title = 0;     // and its heading, "Main Menu" (the text object with LanguageID 0x271B; "Extras" on that page)
constexpr std::uint32_t kMainMenuWords = 0x271Bu;
constexpr std::uint32_t kItem1 = 0x52E039F3u;  // bStringHash("MENUITEM_1"); the others follow
constexpr std::uint32_t kHiddenName = 0x0E7A0000u;  // (no object's hash)
constexpr std::uint32_t kNames = native::modern_memory::kMenuObjects6 + 0x2A0u;  // our strings the game is handed: the movie's file, a screen's name
static_assert(kNames + 0x60 <= native::modern_memory::kMenuObjects6 + native::modern_memory::kMenuObjects6Size);
int number_of(std::uint32_t item_hash) { return item_hash >= kItem1 && item_hash < kItem1 + 6u ? static_cast<int>(item_hash - kItem1) + 1 : 0; }
Row row(int number) {
    static constexpr Row kNone = {Act::none, "", ""};
    // (the lead, 2026-12-22: "We will also cut out the studio, inplace of the studio we will add a 4th track, which will be palm city night. We
    // will remove the night track from the track select as well") Studio's row gone (Act::studio stays for its code), Test Map 4 = track 69
    // (the lead, 2026-12-25) Test Map 4 gone again: Palm City Night is Palm City's third time of day on the track select (new_tracks.cpp night_row;
    // Act::map4 stays for its code)
    static constexpr Row kExtras[4] = {{Act::editor, "Track Editor", "Build and edit your own tracks."},
                                       {Act::map1, "Test Map 1", "Autumn Crossing: baked light and shadows."},
                                       {Act::map2, "Test Map 2", "Tropical Circuit by day: baked light."},
                                       {Act::map3, "Test Map 3", "Tropical Circuit at sunset: baked light."}};
    static constexpr Row kMain[3] = {{Act::custom, "Custom Events", "Your own events, made in the workbench."},
                                     {Act::extras, "Extras", "The track editor and the test maps."},
                                     {Act::exit, "Exit", "Close the game."}};
    if (number < 1 || number > 6) return kNone;
    // (cut 19, RELEASE_CUTS.md) the release's Extras: no Studio (a lighting tool for us)
    // (the rows of kExtras without Studio's, whichever rows kExtras has: the helper's Test Map 4 took Studio's place, 2026-12-22)
    if (g_page == Page::extras && native::release_build()) {
        int n = 0;
        for (const Row &r : kExtras)
            if (r.act != Act::studio && ++n == number) return r;
        return kNone;
    }
    if (g_page == Page::extras) return number <= static_cast<int>(std::size(kExtras)) ? kExtras[number - 1] : kNone;
    if (number <= 3) return {Act::game, "", ""};
    const int k = number - 4 + (native::events::custom_ready() ? 0 : 1);
    static constexpr Row kExtrasRow = {Act::extras, "Extras", "The track editor and the test maps."};  // (cut 19: the release's words)
    if (k == 1 && native::release_build()) return kExtrasRow;
    return k < 3 ? kMain[k] : kNone;
}
int number_with(Act act) {
    for (int n = 1; n <= 6; ++n)
        if (row(n).act == act) return n;
    return 0;
}

std::uint32_t hash_of(const char *text) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (const char *p = text; *p; ++p) h = h * 33u + static_cast<std::uint8_t>(*p);
    return h;
}

void copy_bytes(std::uint32_t to, std::uint32_t from, std::uint32_t n) {
    for (std::uint32_t k = 0; k < n; ++k) ps2::st8(to + k, guest::rd<std::uint8_t>(from + k));
}

// a copy of object `from` (size bytes) at `to`, renamed, its own group, `down` rows lower, appended to the screen's list
void clone(std::uint32_t screen, std::uint32_t from, std::uint32_t size, std::uint32_t to, const char *name, std::uint32_t group) {
    copy_bytes(to, from, size);
    ps2::st32(to + 0x08, hash_of(name));
    for (std::uint32_t k = 0; k < 24; ++k) ps2::st8(to + 0x10 + k, k < std::strlen(name) ? static_cast<std::uint8_t>(name[k]) : 0);
    ps2::st32(to + 0x0C, group);
    ps2::st32(to + 0x2C, 0);  // pFlailerStrip: its own, made when it is first drawn
    ps2::st8(to + 0x2B, 1);   // DirtyFlag
    ps2::st32(to + 0x34, std::bit_cast<std::uint32_t>(guest::rd<float>(from + 0x34) + kRow));  // TopLeftY
    // appended to the screen's ObjectList (a bTList at +0x20: its head node's Prev is the last object)
    const std::uint32_t head = screen + 0x20, last = guest::rd<std::uint32_t>(head + 4);
    ps2::st32(to, head), ps2::st32(to + 4, last);
    ps2::st32(last, to), ps2::st32(head + 4, to);
    ps2::st16(screen + 0x1C, static_cast<std::uint16_t>(guest::rd<std::int16_t>(screen + 0x1C) + 1));  // NumObjects
}

// an item one row under the one whose three objects are at `from` (a text, its mask, its bar: 0x100 apart), at `to`
void add_below(std::uint32_t screen, std::uint32_t from, std::uint32_t to, int number, const char *words) {
    char item[16], mask[16], group_name[24];
    std::snprintf(item, sizeof item, "MENUITEM_%d", number);
    std::snprintf(mask, sizeof mask, "MI_%d_MASK", number);
    std::snprintf(group_name, sizeof group_name, "MENUITEM_%d_GROUP", number);
    const std::uint32_t group = hash_of(group_name), size = static_cast<std::uint32_t>(std::strlen(words)) + 1;
    clone(screen, from, 0x64, to, item, group);
    const std::uint32_t room = std::max<std::uint32_t>({guest::rd<std::uint32_t>(from + 0x54), size, 24u});  // (any page's words)
    ps2::st32(to + 0x54, room), ps2::st32(to + 0x60, 0);
    for (std::uint32_t k = 0; k < room + 1 && 0x64 + k < 0x100; ++k) ps2::st8(to + 0x64 + k, k < size ? static_cast<std::uint8_t>(words[k]) : 0);
    clone(screen, from + 0x100, 0x90, to + 0x100, mask, group);
    clone(screen, from + 0x200, 0x90, to + 0x200, "BOTTOM_MASK", guest::rd<std::uint32_t>(from + 0x20C));
}
void add_item5(std::uint32_t screen) { add_below(screen, kText, kText5, 5, "Extras"); }
void add_item6(std::uint32_t screen) { add_below(screen, kText5, kText6, 6, "Exit"); }

void add_lock(ps2::Cpu &c, std::uint32_t screen);
// a text object's own words (LanguageID 0: the String is drawn), within its room
void set_words(std::uint32_t text, const char *words) {
    const std::uint32_t room = guest::rd<std::uint32_t>(text + 0x54), size = static_cast<std::uint32_t>(std::strlen(words));
    if (size > room) std::fprintf(stderr, "[menu] \"%s\" is cut: the text object %08X holds %u letters\n", words, text, room);
    for (std::uint32_t k = 0; k < room && 0x64 + k < 0x100; ++k) ps2::st8(text + 0x64 + k, k < size ? static_cast<std::uint8_t>(words[k]) : 0);
    ps2::st32(text + 0x60, 0);
    ps2::st8(text + 0x2B, 1);  // DirtyFlag
}
// the page's words and rows into the screen's objects (each time the menu is built)
void apply_page() {
    static std::uint32_t kept[3] = {};  // the game's items' LanguageIDs
    for (int n = 1; n <= 3; ++n) {
        const std::uint32_t o = g_item[n - 1];
        if (!o) continue;
        if (const std::uint32_t id = guest::rd<std::uint32_t>(o + 0x60)) kept[n - 1] = id;
        if (g_page == Page::extras) set_words(o, row(n).words);
        else if (kept[n - 1]) ps2::st32(o + 0x60, kept[n - 1]), ps2::st8(o + 0x2B, 1);
    }
    if (g_title) {
        if (g_page == Page::extras) set_words(g_title, "Extras");
        else ps2::st32(g_title + 0x60, kMainMenuWords), ps2::st8(g_title + 0x2B, 1);
    }
    const std::uint32_t slot[3] = {kText, kText5, kText6};
    // Six rows (Custom Events there) do not fit the panel at the game's 55 a row - the sixth lay on the line of words under it: 46 a row then, the
    // masks 36 high (16 x 2.25) with the 10 of the bar under each, as the game's 45 + 10. Five rows: the game's own places
    if (g_item[0] && g_mask[0] && g_mask[1]) {
        static float full = 0;  // the masks' ScaleY as loaded
        if (full == 0) full = guest::rd<float>(g_mask[1] + 0x3C);
        const bool six = row(6).act != Act::none;
        const float pitch = six ? 46.0f : kRow, high = six ? 2.25f : full;
        const float text1 = guest::rd<float>(g_item[0] + 0x34), mask1 = guest::rd<float>(g_mask[0] + 0x34);
        const auto put = [](std::uint32_t o, float y) {
            if (o) ps2::st32(o + 0x34, std::bit_cast<std::uint32_t>(y)), ps2::st8(o + 0x2B, 1);
        };
        for (int n = 1; n <= 6; ++n) {
            const std::uint32_t text = n <= 3 ? g_item[n - 1] : slot[n - 4], mask = n <= 3 ? g_mask[n - 1] : slot[n - 4] + 0x100u, bar = n <= 3 ? g_bar[n - 1] : slot[n - 4] + 0x200u;
            const float down = pitch * static_cast<float>(n - 1);
            put(text, text1 + down), put(mask, mask1 + down), put(bar, mask1 + down + 16.0f * high);
            if (mask) ps2::st32(mask + 0x3C, std::bit_cast<std::uint32_t>(high));
        }
    }
    for (int n = 4; n <= 6; ++n) {
        const Row r = row(n);
        const std::uint32_t to = slot[n - 4];
        const bool hidden = r.act == Act::none;
        if (!hidden) set_words(to, r.words);
        if (n < 6) continue;  // (rows 4 and 5 are on every page)
        ps2::st32(to + 0x08, hidden ? kHiddenName + 6u : kItem6);
        ps2::st32(to + 0x100 + 0x08, hidden ? kHiddenName + 0x16u : hash_of("MI_6_MASK"));
        for (const std::uint32_t o : {to, to + 0x100u, to + 0x200u}) ps2::st8(o + 0x29, hidden ? 0 : 1), ps2::st8(o + 0x2B, 1);  // Visible, DirtyFlag
    }
    std::fprintf(stderr, "[menu] the main menu's page: %s\n", g_page == Page::extras ? "Extras" : "main");
}

// the fourth item into the main menu's screen chunk (once per loaded front end: the screen's list is looked through)
void add_item(ps2::Cpu &c) {
    std::uint32_t screen = 0;
    {
        const ps2::Cpu saved = c;
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(kMainMenu);
        ps2::call(c, game::FindFlailerScreen, 32);
        screen = c.r[2].w[0];
        c = saved;
    }
    if (!screen) return;
    const std::uint32_t head = screen + 0x20;
    std::uint32_t item = 0, mask = 0, bar = 0;
    g_item[0] = g_item[1] = g_item[2] = g_title = 0;
    for (int n = 0; n < 3; ++n) g_mask[n] = g_bar[n] = 0;
    static constexpr std::uint32_t kGameMasks[3] = {0x6E34E350u, 0x708A0BF1u, 0x72DF3492u};  // MI_1_MASK .. MI_3_MASK
    static std::uint32_t title_at = 0;  // (its place in the screen, once seen: on Extras its LanguageID is 0, and its name is NONAME as others')
    bool has4 = false, has6 = false;
    float bar_y = -1e9f;
    for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n) {
        const std::uint32_t h = guest::rd<std::uint32_t>(o + 0x08);
        has4 = has4 || h == kItem4, has6 = has6 || h == kItem6 || h == kHiddenName + 6u;
        if (h >= kItem1 && h <= kItem3) g_item[h - kItem1] = o;
        for (int n = 0; n < 3; ++n)
            if (h == kGameMasks[n]) g_mask[n] = o;
        if (h == kBottomMask && o != kBarCopy && o != kBarCopy5 && o != kBarCopy6) {  // the game's three, kept from the top down
            std::uint32_t in = o;
            for (std::uint32_t &b : g_bar) {
                if (!b || guest::rd<float>(in + 0x34) < guest::rd<float>(b + 0x34)) std::swap(b, in);
                if (!in) break;
            }
        }
        if (guest::rd<std::uint8_t>(o + 0x28) == 1 && (title_at ? o - screen == title_at : guest::rd<std::uint32_t>(o + 0x60) == kMainMenuWords)) g_title = o, title_at = o - screen;
        if (h == kItem3) item = o;
        if (h == kMask3) mask = o;
        if (h == kBottomMask && guest::rd<float>(o + 0x34) > bar_y) bar = o, bar_y = guest::rd<float>(o + 0x34);
    }
    if (has4) {  // there already
        if (!has6) add_item6(screen);
        apply_page();
        return;
    }
    if (!item || !mask || !bar) {
        std::fprintf(stderr, "[menu] the main menu's item 3 not found (item %08X mask %08X bar %08X): no TRACK EDITOR\n", item, mask, bar);
        return;
    }
    const std::uint32_t group = hash_of("MENUITEM_4_GROUP");
    // the text: FlailerTextChunk (0x64 bytes and its String), our own words (LanguageID 0: the String is drawn)
    clone(screen, item, 0x64, kText, "MENUITEM_4", group);
    const char kWords[] = "Custom Events";  // (as the other items: mixed case; apply_page writes the page's)
    const std::uint32_t room = std::max<std::uint32_t>({guest::rd<std::uint32_t>(item + 0x54), sizeof kWords, 24u});
    ps2::st32(kText + 0x54, room);  // MaxChars
    ps2::st32(kText + 0x60, 0);     // LanguageID
    for (std::uint32_t k = 0; k < room + 1 && 0x64 + k < 0x100; ++k) ps2::st8(kText + 0x64 + k, k < sizeof kWords ? static_cast<std::uint8_t>(kWords[k]) : 0);
    // its highlight mask and the bar under it: FlailerBitmapChunks (0x90)
    clone(screen, mask, 0x90, kMaskCopy, "MI_4_MASK", group);
    clone(screen, bar, 0x90, kBarCopy, "BOTTOM_MASK", guest::rd<std::uint32_t>(bar + 0x0C));
    add_item5(screen);
    add_item6(screen);
    add_lock(c, screen);
    std::fprintf(stderr, "[menu] rows 4 - 6 added to the main menu (screen %08X)\n", screen);
    apply_page();
}

// FlailerMenu::FlailerMenu(this, parent_screen, callback, start_item, item_name): the fourth item in first on the main menu
bool g_reentry = false;
bool flailer_menu(ps2::Cpu &c) {
    if (native::photo_mode::menu_ctor(c)) return true;  // (H119: the pause menu's PHOTO MODE; one handler a hook)
    if (g_reentry || !native::modern_mode::on()) return false;
    const std::uint32_t parent = c.r[5].w[0];
    native::lan_menu::menu_ctor(c);  // (LAN play: the LAN Play row of the Hot Pursuit / World Racing menus, lan_menu.cpp)
    native::player_names::menu_ctor(c);  // (H164: the Player Names screen's row for players 3 / 4, player_names.cpp)
    native::pad_manage::menu_ctor(c);  // (the Controller page's Manage row, pad_manage.cpp)
    if (parent) native::new_tracks::add_tod_item(c, guest::rd<std::uint32_t>(parent + 0x14));  // (the track select: the snow choice's name, new_tracks.cpp)
    if (!parent || guest::rd<std::uint32_t>(parent + 0x14) != kMainMenu) return false;  // FlailerScreen::ScreenHash
    add_item(c);
    return false;  // the game's own constructor runs, and finds MENUITEM_4
}

// (the lead 2026-12-12: "when i press track editor in the main menu it takes me to track select, i select the track and
// get to editing, the race type would be free run with no traffic in a zonda, same as before") Picked, the item sets a
// one-player free run (Fred.GameType FRED_CHALLENGE_GAME_FREE_RUN, the 360 Spider as that mode's car) and opens the game's own
// track select ("Select Track", ChangeToScreen(name, 1) as the car select does; its back button returns to the main
// menu). The track and direction chosen there, SelectTrackScreen::StartRace (hooked) finds the editor pending: the race's
// settings (no traffic, no AI, no cops) and the editor's session set, then the game's own StartRace - which for a free
// run sets a single race of 0 laps on the chosen track and calls FrontendDatabase::StartRace.
enum class Pending { none, editor, studio };
Pending g_pending = Pending::none;
void editor_race_settings() {
    const std::uint32_t rp = game::TheRaceParameters;
    ps2::st32(rp + 0x010, 0);     // TrafficDensity
    ps2::st32(rp + 0x014, 0);     // TrafficOncoming
    ps2::st32(rp + 0x020, 1);     // RaceType: single race
    ps2::st32(rp + 0x02C, 0);     // NumLapsInRace: 0, a free run (no end)
    ps2::st32(rp + 0x030, 1);     // NumPlayerCars
    ps2::st32(rp + 0x034, 0);     // NumAICars
    ps2::st32(rp + 0x258, 0);     // EventTreeRace
    for (const std::uint32_t off : {0x25Cu, 0x260u, 0x264u, 0x268u, 0x26Cu, 0x270u, 0x274u}) ps2::st32(rp + off, 0);  // no cops, tickets, blocks, ..., helicopter, be a cop
    const std::uint32_t fred = game::Fred;
    ps2::st32(fred + 0x1072C, 6);  // GameType: FRED_CHALLENGE_GAME_FREE_RUN
    ps2::st32(fred + 0x10734, 1);  // NumPlayerCars
    // player 1's car for a free run: FrontendPlayers[0] (+0x10738).RideInfoByGameMode[6] (+0x674, 8 each): the 360 Spider,
    // its red (SPIDER_SKIN2; the skins count from 1)
    const std::uint32_t ride = fred + 0x10738 + 0x674 + 6 * 8;
    ps2::st32(ride, 21);                                  // Type
    ps2::st8(ride + 4, 0), ps2::st8(ride + 5, 2);         // InstanceIndex, SkinNumber
    ps2::st8(ride + 6, 1), ps2::st8(ride + 7, 1);         // HasDash, CanBeVertexDamaged
}
// The screen is changed by the game's own code, not from the hook (ChangeToScreen called from here hung, 2026-12-12, as
// it did for CUSTOM EVENTS 2026-11-24): the pick goes on as OPTIONS (MENUITEM_3: ChangeToScreen("Options", 1)), and
// FlailerScreenList::ChangeToScreen (hooked) is handed "Select Track" in place of that name, once.
const char *g_swap_screen = nullptr;
void open_track_select(Pending what) {
    editor_race_settings();
    g_pending = what, g_swap_screen = "Select Track";
    std::fprintf(stderr, "[menu] %s: the track select (a free run, the red 360 Spider, no traffic)\n", what == Pending::studio ? "STUDIO" : "TRACK EDITOR");
}
// FlailerScreenList::ChangeToScreen(this, name, push)
bool change_to_screen(ps2::Cpu &c) {
    if (const std::uint32_t ra = native::lan_menu::take_jump_ra()) c.r[31].sd[0] = static_cast<std::int32_t>(ra);  // (LAN play: host_race's jump here)
    if (!g_swap_screen) g_swap_screen = native::lan_menu::take_swap_screen();  // (the LAN Play page of the Hot Pursuit / World Racing menu)
    native::lan_menu::screen_change(c);  // (LAN play: a guest's car select goes on to the lobby)
    if (!g_swap_screen) return false;
    const std::uint32_t name = native::modern_memory::kScratch + 0xF00;
    for (std::uint32_t k = 0; k <= std::strlen(g_swap_screen) && k < 31; ++k) ps2::st8(name + k, static_cast<std::uint8_t>(g_swap_screen[k]));
    g_swap_screen = nullptr;
    c.r[5].sd[0] = static_cast<std::int32_t>(name);
    return false;  // the game's own, to the track select (or the main menu's other page)
}
// SelectTrackScreen::StartRace(this): our free run when TRACK EDITOR or STUDIO opened this track select
bool track_select_start(ps2::Cpu &c) {
    if (const std::uint32_t ra = native::lan_menu::take_laps_ra(); ra) c.r[31].sd[0] = static_cast<std::int32_t>(ra);  // (a LAN guest's track pick came here without the laps box)
    if (native::modern_mode::on() && night_blocked()) return true;  // (Palm City Night without ray tracing: as a locked test map, nothing)
    if (g_pending == Pending::none || !native::modern_mode::on()) return false;
    const bool editor = g_pending == Pending::editor;
    g_pending = Pending::none;
    editor_race_settings();
    native::studio_cam::set_session(!editor);  // (H159: STUDIO's race opens in its own free camera)
    if (editor) ps2::set_editor_session(true);  // (the keyboard off, F4 the editor's: only in this race - the lead, 2026-11-17)
    std::fprintf(stderr, "[menu] %s: the race starts on the track chosen\n", editor ? "TRACK EDITOR" : "STUDIO");
    return false;  // the game's own: the chosen track and direction, 0 laps, FrontendDatabase::StartRace
}

// a guest call (args a0.. a3, f12) on a copy of the registers
std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args, float f12 = 0.0f) {
    const ps2::Cpu saved = c;
    std::uint32_t r = 0;
    {
        ps2::NoUnwind hold;
        int k = 4;
        for (const std::uint32_t a : args) c.r[k++].sd[0] = static_cast<std::int32_t>(a);
        c.f[12] = std::bit_cast<std::uint32_t>(f12);
        ps2::call(c, fn, 32);
        r = c.r[2].w[0];
    }
    c = saved;
    return r;
}

// item 4 lit, as NewMainMenu::HighlightMenuItem does for the game's three (folded into Callback in the release): the
// bars under and over the item (objects 0x32C91DAE / 0xC671680C) to its mask's box (FlailerGetBoundingBox; the game's
// UnderscoreOffset / OverscoreOffset), and the line below the menu (its tAnimatedBlurb, NewMainMenu +4) our words
void highlight_item(ps2::Cpu &c, std::uint32_t mask_hash, const char *words);
// the sixth item's mask (dims it), as SelectionSet::SetCurrentItem does the five others': gone from the lit one
void show_mask6(ps2::Cpu &c, bool on) {
    if (guest::rd<std::uint32_t>(kMaskCopy6 + 0x08) != hash_of("MI_6_MASK")) return;  // (no sixth item)
    call(c, game::FlailerObjectChunk_SetVisibility, {kMaskCopy6, on ? 1u : 0u});
}
// a string of ours the game is handed and may keep (the movie's file, a screen's name), in our memory
std::uint32_t name_at(std::uint32_t slot, const char *text) {
    const std::uint32_t at = kNames + 0x30u * slot;
    for (std::uint32_t k = 0; k < 0x2F && text[k]; ++k) ps2::st8(at + k, static_cast<std::uint8_t>(text[k])), ps2::st8(at + k + 1, 0);
    return at;
}
// The movie behind the page: NewMainMenu's constructor starts "MOVIES\\mainmenu_movie.AVI" itself (FlailerScreenList::StartMovie called from here
// hung, 2026-12-20, as ChangeToScreen does), so on Extras that string of the game's (32 bytes of room) holds the OPTIONS movie's name instead, and the
// main menu's again on the first page. StartMovie leaves a movie whose name is the one playing (FlailerScreenList::MovieFilename, +0x1E4, a pointer
// to this same string): that is pointed at another name of ours first, so the change is seen
void movie_for_page() {
    const char *want = g_page == Page::extras ? "MOVIES\\options_movie_new.AVI" : "MOVIES\\mainmenu_movie.AVI";
    const std::uint32_t at = game::MainMenuMovieName, size = static_cast<std::uint32_t>(std::strlen(want));
    bool same = true;
    for (std::uint32_t k = 0; k <= size; ++k) same = same && guest::rd<std::uint8_t>(at + k) == static_cast<std::uint8_t>(want[k]);
    if (same) return;
    for (std::uint32_t k = 0; k < 32; ++k) ps2::st8(at + k, k < size ? static_cast<std::uint8_t>(want[k]) : 0);
    const std::uint32_t menus = guest::rd<std::uint32_t>(game::CurrentMenuSystem);
    if (menus && guest::rd<std::uint32_t>(menus + 0x1E4u) == at) ps2::st32(menus + 0x1E4u, name_at(0, "-"));
    std::fprintf(stderr, "[menu] the movie behind the main menu: %s\n", want);
}
// Extras > Test Map n: a free run on its track, at once
void start_test_map(ps2::Cpu &c, int map) {
    editor_race_settings();
    const int track = map == 4 ? 69 : native::test_maps::track(map);  // (69: new_tracks.cpp's Palm City Night)
    ps2::st32(game::TheRaceParameters, static_cast<std::uint32_t>(track));  // TrackNumber
    ps2::st32(game::TheRaceParameters_TrackDirection, 0);
    native::studio_cam::set_session(false);
    native::test_maps::set_session(map);  // (map 4, Palm City Night: no look of its own, no session - the night race as it is)
    std::fprintf(stderr, "[menu] TEST MAP %d: a free run on track %d (the red 360 Spider, no traffic)\n", map, track);
    call(c, game::FrontendDatabase_StartRace, {game::Fred});
}
// --- The test maps are locked without ray tracing (the lead, 2026-12-20: "the same locked feature that comes for locked cars in car select ... only
// unlock if the user has set ray tracing to ON. Add a description"). The car select's panel (CarLockedDisplayer: the group LOCKED of "Select Car2P",
// 18DC8E52 - the padlock, "Locked", the lines and the words' ground), its objects copied into the main menu's screen, narrower (296 of its 556) and
// beside the items; it comes in from the right as the game's does (LockedAnimationDelay 0.4 s, LockedAnimationTime 0.5 s). The words: ours, a line an
// object (the game wraps them with RenderTextIntoRectangle when it draws: not from here). A locked map is not started.
constexpr std::uint32_t kSelectCar = 0x18DC8E52u, kLock = native::modern_memory::kLockObjects, kLockGroup = 0x0E7A1000u;
constexpr int kLockLines = 4;
struct LockPart {
    std::uint32_t hash;  // in the car select
    bool text;
    float x, y, sx, sy;  // where it rests here (640 x 480); a scale of 0: as loaded
};
constexpr LockPart kLockParts[] = {
    {0xA8AF730Bu, false, 340, 126, 5.0f, 10.75f},     // LOCKED_BG2: the black ground of the padlock
    {0x6A096871u, false, 348, 171, 0.5f, 0.5f},       // LOCKED: the padlock (128 x 128)
    {0xA8AF730Au, false, 421, 124, 13.44f, 10.75f},   // LOCKED_BG1
    {0x09C14573u, false, 422, 124, 0.418f, 0},        // LOCKEDHEAD_BGBLUE (512 wide)
    {0x54611600u, true, 426, 124, 0, 0},              // LOCKED_HEADING: "Locked" in the game's language
    {0xDED394D2u, false, 422, 161, 26.75f, 0},        // LOCKED_MIDLINE (8 wide)
    {0x075389FEu, false, 422, 167, 13.375f, 0},       // LOCKED_TEXTBG
    {0xEBE5CC0Du, false, 340, 293, 37.0f, 0},         // LOCKED_BOTTOMLINE (8 wide)
    {0x2A67E2D5u, true, 426, 173, 0, 0},              // LOCKED_TEXTTEST: the words, kLockLines of them 16 apart
};
constexpr int kLockParts_n = static_cast<int>(sizeof kLockParts / sizeof kLockParts[0]), kLockObjects_n = kLockParts_n - 1 + kLockLines;
static_assert(static_cast<std::uint32_t>(kLockObjects_n) * 0x100u <= native::modern_memory::kLockObjectsSize);
constexpr float kLockFrom = 760.0f, kLockLeft = 340.0f;  // (the game's comes from 650: in a wide picture that is on the screen)
constexpr double kLockDelay = 0.4, kLockTime = 0.5;      // CarLockedDisplayer::LockedAnimationDelay / LockedAnimationTime (beta 00327AE4 / 00327AE0)
// (the lead, 2026-12-25: Palm City Night "should be locked like it as well ... the same lock popup as the test maps") two panels of the same
// pieces: the main menu's (the test maps) and the track select's (Night, Palm City's third time of day: new_tracks.cpp), each its own objects
struct Lock {
    std::uint32_t mem;     // its objects (kLockObjects_n x 0x100)
    std::uint32_t group;   // its objects' group hash (their own hashes follow)
    const char *prefix;    // their names (TMLOCK_<k> / TSLOCK_<k>)
    const char *where;
    bool made = false, shown = false;
    float x[kLockObjects_n] = {};
    std::chrono::steady_clock::time_point since;
};
static_assert(static_cast<std::uint32_t>(kLockObjects_n) * 0x100u <= 0xC00u);  // (+0xC00: new_tracks.cpp kTodItem4)
Lock g_menu_lock{kLock, kLockGroup, "TMLOCK_%d", "the main menu"};
Lock g_track_lock{native::modern_memory::kTrackLockObjects, kLockGroup + 0x100u, "TSLOCK_%d", "the track select"};

// (the lead 2026-12-24: "test map 4 also needs ray tracing so it needs to be locked just like others" - map4 came after the lock)
bool test_map(Act a) { return a == Act::map1 || a == Act::map2 || a == Act::map3 || a == Act::map4; }
bool locked(Act a) { return test_map(a) && !native::rt_traced_live(); }
// why, a line an object (some 24 letters fit)
const char *const *lock_words(const Lock &l) {
    static const char *const kNone[kLockLines] = {"This graphics card has", "no ray tracing.", "The test maps need it.", ""};
    static const char *const kAgain[kLockLines] = {"Ray Tracing is set to On.", "Start the game again", "to play the test maps.", ""};
    static const char *const kOff[kLockLines] = {"The test maps need", "ray tracing. Set", "Ray Tracing to On in", "Options, Graphics."};
    static const char *const kNightNone[kLockLines] = {"This graphics card has", "no ray tracing.", "Night needs it.", ""};
    static const char *const kNightAgain[kLockLines] = {"Ray Tracing is set to On.", "Start the game again", "to race at night.", ""};
    static const char *const kNightOff[kLockLines] = {"Night needs ray", "tracing. Set", "Ray Tracing to On in", "Options, Graphics."};
    const bool night = &l == &g_track_lock;
    return !native::settings_menu::ray_tracing_possible() ? (night ? kNightNone : kNone)
           : native::settings_menu::ray_tracing_set()     ? (night ? kNightAgain : kAgain)
                                                          : (night ? kNightOff : kOff);
}
void place_lock(Lock &l) {
    if (!l.made) return;
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - l.since).count();
    const float in = static_cast<float>(std::clamp((t - kLockDelay) / kLockTime, 0.0, 1.0));
    const float off = l.shown ? (kLockFrom - kLockLeft) * (1.0f - in) * (1.0f - in) : 0.0f;
    for (int k = 0; k < kLockObjects_n; ++k) {
        const std::uint32_t o = l.mem + static_cast<std::uint32_t>(k) * 0x100u, x = std::bit_cast<std::uint32_t>(l.x[k] + off);
        if (guest::rd<std::uint32_t>(o + 0x30) != x) ps2::st32(o + 0x30, x), ps2::st8(o + 0x2B, 1);
        // (the pieces past the 4:3 edge are cut there, the words are not: they stood alone in a wide picture's margin while the panel came in)
        const std::uint8_t seen = l.shown && (!kLockParts[std::min(k, kLockParts_n - 1)].text || l.x[k] + off <= 600.0f) ? 1 : 0;
        if (guest::rd<std::uint8_t>(o + 0x29) != seen) ps2::st8(o + 0x29, seen), ps2::st8(o + 0x2B, 1);
    }
}
void show_lock(Lock &l, bool on) {
    if (!l.made || on == l.shown) return;
    l.shown = on, l.since = std::chrono::steady_clock::now();
    if (on) {
        const char *const *words = lock_words(l);
        for (int k = 0; k < kLockLines; ++k) set_words(l.mem + static_cast<std::uint32_t>(kLockParts_n - 1 + k) * 0x100u, words[k]);
    }
    for (int k = 0; k < kLockObjects_n; ++k) {
        const std::uint32_t o = l.mem + static_cast<std::uint32_t>(k) * 0x100u;
        ps2::st8(o + 0x29, on ? 1 : 0), ps2::st8(o + 0x2B, 1);
    }
    place_lock(l);
}
void place_lock() { place_lock(g_menu_lock); }
void show_lock(bool on) { show_lock(g_menu_lock, on); }
void add_lock(ps2::Cpu &c, std::uint32_t screen, Lock &l) {
    l.made = l.shown = false;
    const std::uint32_t from = call(c, game::FindFlailerScreen, {kSelectCar});
    if (!from) {
        std::fprintf(stderr, "[menu] the car select's screen is not loaded: no Locked panel on %s\n", l.where);
        return;
    }
    std::uint32_t found[kLockParts_n] = {};
    const std::uint32_t head = from + 0x20;
    for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n)
        for (int k = 0; k < kLockParts_n; ++k)
            if (guest::rd<std::uint32_t>(o + 0x08) == kLockParts[k].hash && guest::rd<std::uint8_t>(o + 0x28) == (kLockParts[k].text ? 1 : 2)) found[k] = o;
    for (int k = 0; k < kLockParts_n; ++k)
        if (!found[k]) {
            std::fprintf(stderr, "[menu] the car select's object %08X not found: no Locked panel on %s\n", kLockParts[k].hash, l.where);
            return;
        }
    const std::uint32_t list = screen + 0x20;
    for (std::uint32_t o = guest::rd<std::uint32_t>(list), n = 0; o && o != list && n < 1024; o = guest::rd<std::uint32_t>(o), ++n)
        if (o == l.mem) {  // (already in this screen's list: the screen's menu built again)
            l.made = true;
            return;
        }
    for (int k = 0; k < kLockObjects_n; ++k) {
        const int part = std::min(k, kLockParts_n - 1), line = k - part;
        const LockPart &p = kLockParts[part];
        const std::uint32_t o = l.mem + static_cast<std::uint32_t>(k) * 0x100u, src = found[part];
        copy_bytes(o, src, p.text ? std::min<std::uint32_t>(0x64u + guest::rd<std::uint32_t>(src + 0x54) + 1u, 0x100u) : 0x90u);
        ps2::st32(o + 0x08, l.group + 1u + static_cast<std::uint32_t>(k)), ps2::st32(o + 0x0C, l.group);
        // (its own name: by the car select's - ..BG.., ..LINE - hud_layout.cpp takes a piece at the 4:3 right edge for a popup's bar and lengthens
        // it to the wide screen's edge: the head and the lines ran out of the panel)
        char name[24] = {};
        std::snprintf(name, sizeof name, l.prefix, k);
        for (std::uint32_t n = 0; n < 24; ++n) ps2::st8(o + 0x10 + n, static_cast<std::uint8_t>(name[n]));
        ps2::st32(o + 0x2C, 0);  // pFlailerStrip: its own
        l.x[k] = p.x;
        ps2::st32(o + 0x30, std::bit_cast<std::uint32_t>(p.x)), ps2::st32(o + 0x34, std::bit_cast<std::uint32_t>(p.y + 16.0f * static_cast<float>(line)));
        if (p.sx != 0) ps2::st32(o + 0x38, std::bit_cast<std::uint32_t>(p.sx));
        if (p.sy != 0) ps2::st32(o + 0x3C, std::bit_cast<std::uint32_t>(p.sy));
        ps2::st8(o + 0x29, 0), ps2::st8(o + 0x2B, 1);
        const std::uint32_t last = guest::rd<std::uint32_t>(list + 4);  // appended to the ObjectList, as clone()
        ps2::st32(o, list), ps2::st32(o + 4, last), ps2::st32(last, o), ps2::st32(list + 4, o);
        ps2::st16(screen + 0x1C, static_cast<std::uint16_t>(guest::rd<std::int16_t>(screen + 0x1C) + 1));
    }
    l.made = true;
    std::fprintf(stderr, "[menu] the Locked panel added to %s (%d objects from the car select's)\n", l.where, kLockObjects_n);
}
void add_lock(ps2::Cpu &c, std::uint32_t screen) { add_lock(c, screen, g_menu_lock); }

void highlight_item(ps2::Cpu &c, std::uint32_t mask_hash, const char *words) {
    const std::uint32_t menu = guest::rd<std::uint32_t>(game::NewMainMenu_pInstance);
    if (!menu) return;
    const std::uint32_t screen = guest::rd<std::uint32_t>(menu);  // NewMainMenu::ScreenHash
    const std::uint32_t box = native::modern_memory::kScratch;     // x1 y1 x2 y2
    call(c, game::FlailerGetBoundingBox, {screen, mask_hash, box, box + 4, box + 8, box + 12});
    const float y1 = static_cast<float>(guest::rd<std::int32_t>(box + 4)), y2 = static_cast<float>(guest::rd<std::int32_t>(box + 12));
    call(c, game::FlailerSetTopLeftY_f, {screen, 0x32C91DAEu}, y2 + guest::rd<float>(game::UnderscoreOffset));
    call(c, game::FlailerSetTopLeftY_f, {screen, 0xC671680Cu}, y1 - guest::rd<float>(game::OverscoreOffset));
    const std::uint32_t text = box + 0x40;
    for (std::uint32_t k = 0; k <= std::strlen(words) && k < 0x80; ++k) ps2::st8(text + k, static_cast<std::uint8_t>(words[k]));
    call(c, game::tAnimatedBlurb_NewText_str, {menu + 4, text});
}

// NewMainMenu::Callback(msg, d): MENUITEM_SELECT (1) of MENUITEM_4 starts the editor's race; MENUITEM_HIGHLIGHT (4) of it:
// the game's own handling, then the bars and the line moved to it; the rest: the game's
bool g_reentry_callback = false;
bool main_menu(ps2::Cpu &c) {
    if (g_reentry_callback || !native::modern_mode::on()) return false;
    const std::uint32_t msg = c.r[4].w[0], d = c.r[5].w[0];
    // back at the main menu (its callback runs: an item lit or picked): the track editor's session is over - the keyboard,
    // F4 and the controller as in any other race (the lead, 2026-11-17)
    if (ps2::editor_session() && !guest::rd<std::uint32_t>(game::pRaceCoordinator)) ps2::set_editor_session(false);
    if (!guest::rd<std::uint32_t>(game::pRaceCoordinator)) native::studio_cam::set_session(false);
    if (msg == 4) g_pending = Pending::none;  // (back from the editor's track select: an ordinary track select next time)
    if (msg == 4) native::events::custom_off();  // (back at the main menu: the Custom tree off until CUSTOM EVENTS is picked)
    const auto games = [&] {  // the game's own handling, here
        const ps2::Reg128 ra = c.r[31];
        {
            ps2::NoUnwind hold;
            g_reentry_callback = true;
            ps2::call(c, game::NewMainMenu_Callback, 32);
            g_reentry_callback = false;
        }
        c.r[31] = ra;
    };
    if (msg == 11) {  // SCREEN_ACTIVATE: the menu is built (the page's objects are set: flailer_menu); a test map's race is over
        show_lock(false);
        native::test_maps::set_session(0);
        movie_for_page();
        if (g_stand && d) ps2::st32(d + 8, static_cast<std::uint32_t>(g_stand));  // Param: the item it opens on (the game's constructor leaves it)
        g_stand = 0;
        return false;  // the game's own, not called from here: it changes the movie, which waits (called from a hook it hangs)
    }
    if (msg == 17 && g_page == Page::extras) {  // SCREEN_BACK_BUTTON on Extras: the game goes back to the screen pushed here, the main menu's first page
        g_page = Page::main, g_stand = number_with(Act::extras);
        if (const std::uint32_t menus = guest::rd<std::uint32_t>(game::CurrentMenuSystem)) call(c, game::ScreenStack_Push, {menus, name_at(1, "New Main Menu")});  // (BackButtonStack: +0)
        return true;  // (Param stays 1: back; the game's own handler would refuse it)
    }
    const std::uint32_t picked = d ? guest::rd<std::uint32_t>(d) : 0;
    const int number = msg == 1 || msg == 4 ? number_of(picked) : 0;
    const Row r = row(number);
    if (msg == 4) show_mask6(c, picked != kItem6);
    if (msg == 4) show_lock(locked(r.act));
    if (msg == 18) place_lock();  // SCREEN_TICK: the panel coming in
    if (r.act == Act::none || r.act == Act::game) return false;
    if (msg == 1) {
        switch (r.act) {
        case Act::custom:  // the Custom tree: the game's own WORLD RACING handling goes on (MENUITEM_2's hash)
            native::events::open_custom(c);
            ps2::st32(d, 0x52E039F4u);
            return false;
        case Act::extras:  // the same screen again, its other page (the game's own OPTIONS handling goes on; its screen's name is swapped)
            g_page = Page::extras, g_stand = 1, g_swap_screen = "New Main Menu";
            ps2::st32(d, kItem3);
            return false;
        case Act::exit:
            ps2::halt("Exit, the main menu");
            return true;
        case Act::editor:
        case Act::studio:
            g_stand = number;  // (back from the track select: on this item)
            open_track_select(r.act == Act::studio ? Pending::studio : Pending::editor);
            ps2::st32(d, kItem3);  // (the game's own OPTIONS handling goes on; its screen's name is swapped)
            return false;
        default:
            if (locked(r.act)) return true;  // (as a locked car: nothing)
            g_stand = number;
            start_test_map(c, r.act == Act::map1 ? 1 : r.act == Act::map2 ? 2 : r.act == Act::map3 ? 3 : 4);
            return true;
        }
    }
    games();
    static constexpr std::uint32_t kMasks[3] = {0x6E34E350u, 0x708A0BF1u, 0x72DF3492u};  // MI_1_MASK .. MI_3_MASK
    highlight_item(c, number <= 3 ? kMasks[number - 1] : number == 4 ? kMask4 : number == 5 ? kMask5 : hash_of("MI_6_MASK"), locked(r.act) ? "Locked: needs ray tracing." : r.blurb);
    return true;
}

// CopyFlailerText(to, from): the menu's zoom (tHighlightAnimation::Animate copies the lit item into ANIMATING_MENUITEM
// every frame) copies the text chunk's fields and the first 4 bytes of its String only - the game's items take their
// words from the language table (LanguageID), ours carries its own: the zoom showed "Trac" and the rest of whatever its
// buffer held ("Tracon"). After the game's copy, the whole of our words (the zoom's buffer holds 16)
bool g_reentry_copy = false;
bool copy_text(ps2::Cpu &c) {
    const std::uint32_t from = c.r[5].w[0];
    const bool page = g_page == Page::extras && from && (from == g_item[0] || from == g_item[1] || from == g_item[2]);  // (the game's items with our words)
    if (g_reentry_copy || (from != kText && from != kText5 && from != kText6 && from != native::photo_mode::item_text() && !page)) return false;
    const std::uint32_t to = c.r[4].w[0];
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_copy = true;
        ps2::call(c, game::CopyFlailerText, 32);
        g_reentry_copy = false;
    }
    c.r[31] = ra;
    for (std::uint32_t k = 0; k < 15; ++k) {
        const std::uint8_t ch = guest::rd<std::uint8_t>(from + 0x64 + k);
        ps2::st8(to + 0x64 + k, ch);
        if (!ch) break;
    }
    ps2::st8(to + 0x64 + 15, 0);
    return true;
}

}  // namespace

// (2026-12-25) the track select's Locked panel: its objects into the screen when its menu is built (new_tracks.cpp add_tod_item finds the screen),
// shown each frame while Palm City Night is the chosen time of day without ray tracing (new_tracks::night_locked), coming in as the main menu's
void add_track_lock(ps2::Cpu &c, std::uint32_t screen) { add_lock(c, screen, g_track_lock); }
void frame() {
    if (!g_track_lock.made) return;
    if (ps2::ld32(game::InGameFlag)) {
        g_track_lock.made = g_track_lock.shown = false;  // (the screen's objects are gone with the front end; made again at the next track select)
        return;
    }
    const bool want = native::new_tracks::night_locked();
    if (want != g_track_lock.shown) std::fprintf(stderr, "[menu] the track select: Palm City Night %s\n", want ? "locked (no ray tracing): the Locked panel" : "- the Locked panel away");
    show_lock(g_track_lock, want);
    place_lock(g_track_lock);
}
bool night_blocked() {
    if (!native::new_tracks::night_locked()) return false;
    std::fprintf(stderr, "[menu] the track select: Palm City Night is locked without ray tracing - no race\n");
    return true;
}

}  // namespace native::track_editor_menu

NFS_NATIVE(game::FlailerMenu_ctor_hook, "FlailerMenu::FlailerMenu", native::track_editor_menu::flailer_menu);
NFS_NATIVE(game::NewMainMenu_Callback_hook, "NewMainMenu::Callback", native::track_editor_menu::main_menu);
NFS_NATIVE(game::CopyFlailerText_hook, "CopyFlailerText", native::track_editor_menu::copy_text);
NFS_NATIVE(game::FlailerScreenList_ChangeToScreen_hook, "FlailerScreenList::ChangeToScreen", native::track_editor_menu::change_to_screen);
NFS_NATIVE(game::SelectTrackScreen_StartRace_hook, "SelectTrackScreen::StartRace", native::track_editor_menu::track_select_start);
