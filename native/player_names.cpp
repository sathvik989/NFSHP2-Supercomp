// Players 3 / 4's names (H164; the lead, 2026-12-22: "The game has player names for controllers in the settings. We didnt implement a naming
// option for 3 and 4 so its time to do that now"), the game's own way: its Player Names screen, its rows, its on-screen keyboard - and the
// game's scrolling list (scroll_list.hpp; the lead, 2026-12-23: "I think scrolling is the neatest and goes with the game").
//
// The game's (FRONTEND.md "Player names"): Options -> Player Names is the screen "NameEntry" (617A4E0A; class NameEntry, 0x304: State +0 - 0 the
// menu, 1 the keyboard; ScreenHash +4; its tKeyboard +8 with Player +4 (so +0xC); mHighlightAnimation +0x104, mSelectionChangeAnimation +0x124,
// mLeftRightArrow +0x144, mBlurbyText +0x164). Four rows: MENUITEM_1 / _3 "Name" of players 1 / 2 (Cross opens the keyboard - only for that
// player's own controller), MENUITEM_2 / _4 "Gender" (Left / Right). The keyboard reads and writes the name straight in the profile
// (Fred.FrontendPlayers[Player].mPlayerSettings.PlayerName, 7 letters typed, the field 12), the gender rows the byte beside it (PreferredGender);
// both are slots 0 / 1 in the code (the texts P1NAME / P2NAME, the letters P1C1.. / P2C1.., the profile's two FrontendPlayerInfo).
// Ours: ONE list of eight rows, Name and Gender of players 1 to 4, a row every 37 from y 71; seven places show, the list scrolls (the game's
// tScrollingMenuList through scroll_list.cpp, slot 0):
// - the rows of players 3 / 4 are copies of the screen's own texts (MENUITEM_5 .. _8, "Player 3" / "Player 4" at the left, P3NAME / P4NAME,
//   P3_GENDER / P4_GENDER) in our block, linked into the screen's list before FlailerMenu::FlailerMenu looks for its items (menu_ctor); player
//   2's rows move up under player 1's (the game's stand two rows lower);
// - a row's message is the game's own NameEntry::HandleEvent's work for its slot's row (players 1 / 3: slot 0, players 2 / 4: slot 1): the
//   handler runs with the item's name set to the slot's; for players 3 / 4 their names and genders are in the profile's two slots for that
//   call - put there before it and taken out again after it, so the profile (and the game's save) never holds them between two calls - and
//   the port is the slot's (any controller may set players 3 / 4; players 1 / 2 stay each to their own controller, as the game has it);
// - the highlight, the value's zoom, the left / right arrows and the line under the menu are set by us for the real row (the game's would
//   light the slot's);
// - the keyboard is the game's, for the slot: its letters (P1C1.. / P2C1..) scroll with the list and stand a player-pair lower while player
//   3 / 4 types; the list's lowest place is the fifth (y 219) and its clip ends at y 256 while the keyboard is up (its panel covers from 260),
//   so the edited row comes to stand above it.
// Kept: in memory, and in the port's save (save_file.hpp) as the part NAMS ("names 1", then a line a player: the gender's digit, a space, the
// name) - the game's own save data is not touched. Defaults "Player3" / "Player4" (the game's are "Player1" / "Player2").
// Read: native::players::name_of (the LAN lobby's names: lan_menu.cpp), native::players::put_name (the race's players 3 / 4: players.cpp).
// Modern with the moved player tables (players.hpp moved()) only; NFS_NAMES_LOG=1 says what it does.

#include "player_names.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "players.hpp"
#include "save_file.hpp"
#include "scroll_list.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <string>

namespace native::player_names {

namespace {

constexpr std::uint32_t name_hash(const char *s) {  // bStringHash
    std::uint32_t h = 0xFFFFFFFFu;
    for (; *s; ++s) h = h * 33u + static_cast<std::uint8_t>(*s);
    return h;
}
constexpr std::uint32_t kScreen = 0x617A4E0Au;  // "NameEntry"
constexpr std::uint32_t kItem1 = 0x52E039F3u;   // MENUITEM_1, the others follow; row r (0 .. 7): player r / 2's Name (even) / Gender (odd)
static_assert(name_hash("MENUITEM_1") == kItem1);
constexpr int kRows = 8;
constexpr std::uint32_t kNameText[4] = {0x71450A81u, 0x71572302u, name_hash("P3NAME"), name_hash("P4NAME")};
constexpr std::uint32_t kGenderText[4] = {0xD6F9D954u, 0xC33BAE35u, name_hash("P3_GENDER"), name_hash("P4_GENDER")};
// the texts at the left: the game's two are NONAME (found by their words' id), named by us so the list can take them
constexpr std::uint32_t kLabel[4] = {name_hash("PLAYER1_LABEL"), name_hash("PLAYER2_LABEL"), name_hash("PLAYER3_LABEL"), name_hash("PLAYER4_LABEL")};
constexpr std::uint32_t kLabelText[2] = {160205u, 160206u};         // "Player 1", "Player 2"
constexpr std::uint32_t kLetter[2] = {0x001A9F14u, 0x001AA355u};    // P1C1, P2C1; seven each
constexpr std::uint32_t kLeftArrow = 0xD1CDA594u, kRightArrow = 0x9345E4A7u;
constexpr std::uint32_t kRowBlurb = 150800u;                        // "Enter name for Player 1." .. +3 "Set the gender for Player 2."
constexpr std::uint32_t kMale = 160004u, kFemale = 160005u;
constexpr int kList = 0;  // scroll_list's slot
// Fred (FrontendDatabase, both builds): FrontendPlayers[2] +0x10738 (FrontendPlayerInfo 0x6D0: mPlayerSettings +0x644; cPlayerSettings:
// PreferredGender +7, PlayerName +0x14, 12)
constexpr std::uint32_t kFredPlayers = game::Fred + 0x10738u, kInfoSize = 0x6D0u, kInfoSettings = 0x644u;
constexpr std::uint32_t kGender = 0x07u, kName = 0x14u, kNameSize = 12u;
// ScreenMessage
constexpr std::uint32_t kSelect = 1u, kHighlight = 4u, kLeft = 6u, kRight = 7u, kUp = 8u, kDown = 9u, kBack = 17u, kTick = 18u;
// our language ids (0x7F0A.. audio / advanced, 0x7F0D.. the new cars, 0x7F0E.. events / tracks / graphics, 0x7F0F.. the player count)
enum Text : std::uint32_t { kLabel3 = 0x7F0B0000u, kLabel4, kBlurb3, kTexts = kBlurb3 + 4u };
// our block: the words +0 (0x40 an id), FlailerPrintf's "%s" and its line, the ten texts (0x80 each: rows 5 .. 8, the labels, names and
// genders of players 3 / 4)
constexpr std::uint32_t kBlock = native::modern_memory::kPlayerNames, kWords = kBlock, kSlot = 0x40u;
constexpr std::uint32_t kFormat = kBlock + 0x200u, kLine = kBlock + 0x210u, kOurs = kBlock + 0x300u, kOursSize = 0x80u, kOursCount = 10u;
static_assert(kWords + (kTexts - kLabel3) * kSlot <= kFormat && kLine + 0x10u <= kOurs && kOurs + kOursCount * kOursSize <= kBlock + native::modern_memory::kPlayerNamesSize);

// The looks: the compiled values, or the looks file's (scroll_list.hpp NFS_SCROLL_FILE; keys names.<name>) - read when the screen is built and
// whenever the file is written again while the screen is open (relayout). x of -1: where the game's objects stand.
struct Looks {
    float top_y = 71.0f, row_step = 37.0f;              // the rows (the game's: 71 / 108, 219 / 255)
    int places = 7, keyboard_places = 5;                // rows shown; with the keyboard up (its panel covers from y 260)
    float name_down = 2.0f, gender_down = 3.0f;         // a name / a gender word under its row's y (P1NAME 73, P1_GENDER 111)
    float label_x = -1.0f, item_x = -1.0f, value_x = -1.0f, letter_step = 20.0f;  // "Player n", "Name" / "Gender", the values; a typed letter's step
    float arrow_x = 128.0f, up_down = 6.0f, down_down = 8.0f;  // the scroll arrows: between the labels and the rows; under the first / last place's y
    float clip_x = 8.0f, clip_up = 2.0f, clip_w = 624.0f, clip_short = 6.0f;  // the clip region: above the first row's y; short of the places' end
    std::string label3, label4;                         // the words at the left for players 3 / 4 (none: the game's with the number changed)
} L;
void read_looks() {
    using native::scroll_list::tune;
    const Looks d;
    L.top_y = tune("names.top_y", d.top_y), L.row_step = tune("names.row_step", d.row_step);
    L.places = static_cast<int>(tune("names.places", static_cast<float>(d.places))), L.keyboard_places = static_cast<int>(tune("names.keyboard_places", static_cast<float>(d.keyboard_places)));
    if (L.places < 2 || L.places > kRows) L.places = d.places;
    if (L.keyboard_places < 1 || L.keyboard_places > L.places) L.keyboard_places = L.places < d.keyboard_places ? L.places : d.keyboard_places;
    L.name_down = tune("names.name_down", d.name_down), L.gender_down = tune("names.gender_down", d.gender_down);
    L.label_x = tune("names.label_x", d.label_x), L.item_x = tune("names.item_x", d.item_x), L.value_x = tune("names.value_x", d.value_x);
    L.letter_step = tune("names.letter_step", d.letter_step);
    L.arrow_x = tune("names.arrow_x", d.arrow_x), L.up_down = tune("names.up_down", d.up_down), L.down_down = tune("names.down_down", d.down_down);
    L.clip_x = tune("names.clip_x", d.clip_x), L.clip_up = tune("names.clip_up", d.clip_up), L.clip_w = tune("names.clip_w", d.clip_w), L.clip_short = tune("names.clip_short", d.clip_short);
    L.label3 = native::scroll_list::tune_text("names.label3", ""), L.label4 = native::scroll_list::tune_text("names.label4", "");
}

bool on() { return native::modern_mode::on() && native::players::moved(); }
bool logging() {
    static const bool v = [] { const char *e = std::getenv("NFS_NAMES_LOG"); return e && *e == '1'; }();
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
void put(std::uint32_t at, const std::string &s, std::size_t room) {
    for (std::size_t i = 0; i < room; ++i) ps2::st8(at + static_cast<std::uint32_t>(i), i < s.size() && i + 1 < room ? static_cast<std::uint8_t>(s[i]) : 0);
}
std::string guest_string(std::uint32_t at, std::uint32_t most) {
    std::string s;
    for (std::uint32_t i = 0; at && i < most; ++i) {
        const char ch = static_cast<char>(ps2::ld8(at + i));
        if (!ch) break;
        s += ch;
    }
    return s;
}

// ---- the names ----
struct Names {
    std::string name[2] = {"Player3", "Player4"};
    int gender[2] = {0, 0};  // PreferredGender: 0 male, 1 female
    bool read = false;       // taken from the save in use (or its defaults)
    bool in_file = false;    // the save has the part
    bool touched = false;    // changed on the screen since
} g;

std::string default_name(int n) { return std::string("Player") + static_cast<char>('1' + n); }
// as the game's field takes it: printable, 11 letters at most; none: the default
std::string clean(std::string s, int n) {
    std::string out;
    for (const char ch : s)
        if (ch >= 0x20 && ch <= 0x7E && out.size() + 1 < kNameSize) out += ch;
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out.empty() ? default_name(n) : out;
}
void load() {
    if (g.read) return;
    g.read = true, g.in_file = false, g.touched = false;
    for (int k = 0; k < 2; ++k) g.name[k] = default_name(2 + k), g.gender[k] = 0;
    const auto part = native::save_file::saved("NAMS", ".names");
    if (!part) return;
    std::istringstream in(std::string(part->begin(), part->end()));
    std::string line;
    if (!std::getline(in, line) || line != "names 1") return;
    g.in_file = true;
    for (int k = 0; k < 2 && std::getline(in, line); ++k) {
        g.gender[k] = !line.empty() && line[0] == '1' ? 1 : 0;
        g.name[k] = clean(line.size() > 2 ? line.substr(2) : std::string(), 2 + k);
    }
    std::fprintf(stderr, "[names] players 3 / 4 from the save: \"%s\", \"%s\"\n", g.name[0].c_str(), g.name[1].c_str());
}
const bool g_part = native::save_file::feature("NAMS", []() -> std::optional<native::save_file::Bytes> {
    if (!g.read || (!g.touched && !g.in_file)) return std::nullopt;  // (never asked for, or the defaults nobody changed: the file's own stays)
    std::string s = "names 1\n";
    for (int k = 0; k < 2; ++k) s += std::string(g.gender[k] ? "1 " : "0 ") + g.name[k] + "\n";
    return native::save_file::Bytes(s.begin(), s.end());
}, [] { g.read = false; });

// the profile's slot k (0, 1): its cPlayerSettings
std::uint32_t slot(int k) { return kFredPlayers + static_cast<std::uint32_t>(k) * kInfoSize + kInfoSettings; }

// players 3 / 4 into the profile's two slots for one call of the game's code, and out again (the slots as they were); out: true when the call
// changed a name or a gender
std::uint8_t g_held[2][kNameSize + 1];
bool g_in = false;
void swap_in() {
    load();
    if (g_in) return;
    g_in = true;
    for (int k = 0; k < 2; ++k) {
        const std::uint32_t s = slot(k);
        for (std::uint32_t i = 0; i < kNameSize; ++i) {
            g_held[k][i] = ps2::ld8(s + kName + i);
            ps2::st8(s + kName + i, i < g.name[k].size() && i + 1 < kNameSize ? static_cast<std::uint8_t>(g.name[k][i]) : 0);
        }
        g_held[k][kNameSize] = ps2::ld8(s + kGender);
        ps2::st8(s + kGender, static_cast<std::uint8_t>(g.gender[k]));
    }
}
bool swap_out() {
    if (!g_in) return false;
    g_in = false;
    bool changed = false;
    for (int k = 0; k < 2; ++k) {
        const std::uint32_t s = slot(k);
        const std::string name = clean(guest_string(s + kName, kNameSize - 1u), 2 + k);
        const int gender = ps2::ld8(s + kGender) ? 1 : 0;
        if (name != g.name[k] || gender != g.gender[k]) {
            changed = true;
            if (logging() || name != g.name[k]) std::fprintf(stderr, "[names] player %d: \"%s\", %s\n", 3 + k, name.c_str(), gender ? "female" : "male");
        }
        g.name[k] = name, g.gender[k] = gender;
        for (std::uint32_t i = 0; i < kNameSize; ++i) ps2::st8(s + kName + i, g_held[k][i]);
        ps2::st8(s + kGender, g_held[k][kNameSize]);
    }
    return changed;
}

// ---- the screen ----
struct Objects {
    std::uint32_t item[kRows] = {}, label[4] = {}, name[4] = {}, gender[4] = {}, letter[2][7] = {};
    bool all() const {
        for (int r = 0; r < kRows; ++r)
            if (!item[r]) return false;
        for (int p = 0; p < 4; ++p)
            if (!label[p] || !name[p] || !gender[p]) return false;
        return true;
    }
} g_obj;
bool g_failed = false;           // the screen is not as expected: the game's own two players only (asked again when the screen is built)
bool g_inside = false;           // our own call of the game's handler
bool g_dirty = false;            // a name or gender of ours changed on this visit: saved when the screen is left
int g_edit = -1;                 // the player whose name the keyboard holds
int g_sync = 0;                  // ticks left in which the keyboard's letters are placed again (their row is scrolling)
std::uint32_t g_typist = 0;      // the controller that opened the keyboard for player 3 / 4
bool g_asking = false;           // our own question to the game's GetTranslatedString

std::uint32_t find_screen(ps2::Cpu &c) { return call(c, game::FindFlailerScreen, {kScreen}); }
template <class F> void each_object(std::uint32_t screen, F f) {
    const std::uint32_t head = screen + 0x20u;
    for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 1024; ++n) {
        const std::uint32_t next = guest::rd<std::uint32_t>(o);
        f(o);
        o = next;
    }
}
// FlailerTextChunk::SetLanguageID, on the object
void set_language(std::uint32_t text, std::uint32_t id) {
    if (!text || ps2::ld32(text + 0x60u) == id) return;
    ps2::st32(text + 0x60u, id);
    ps2::st8(text + 0x64u, 0);  // String
    ps2::st8(text + 0x2Bu, 5);  // DirtyFlag
}
void set_visible(std::uint32_t o, bool shown) {
    if (!o || (ps2::ld8(o + 0x29u) != 0) == shown) return;
    ps2::st8(o + 0x29u, shown ? 1 : 0), ps2::st8(o + 0x2Bu, 1);
}
void set_y(std::uint32_t o, float y) {
    if (!o || std::bit_cast<float>(ps2::ld32(o + 0x34u)) == y) return;
    ps2::st32(o + 0x34u, std::bit_cast<std::uint32_t>(y)), ps2::st8(o + 0x2Bu, 5);
}
void set_x(std::uint32_t o, float x) {
    if (!o || x < 0.0f || std::bit_cast<float>(ps2::ld32(o + 0x30u)) == x) return;
    ps2::st32(o + 0x30u, std::bit_cast<std::uint32_t>(x)), ps2::st8(o + 0x2Bu, 5);
}
// a text of the screen copied into our block as `to`, at the end of the screen's list
void copy_text(std::uint32_t screen, std::uint32_t from, std::uint32_t to, std::uint32_t hash, const char *name) {
    for (std::uint32_t i = 0; i < kOursSize; ++i) ps2::st8(to + i, i < 0x64u ? ps2::ld8(from + i) : 0);
    ps2::st32(to + 0x08u, hash);
    put(to + 0x10u, name, 24);
    ps2::st32(to + 0x2Cu, 0);  // pFlailerStrip: its own
    ps2::st32(to + 0x4Cu, 0);  // ClipToPoly: the list's when it opens
    if (ps2::ld32(to + 0x54u) > kOursSize - 0x65u) ps2::st32(to + 0x54u, kOursSize - 0x65u);  // MaxChars
    ps2::st8(to + 0x29u, 1), ps2::st8(to + 0x2Bu, 5);
    const std::uint32_t head = screen + 0x20u, end = guest::rd<std::uint32_t>(head + 4u);
    ps2::st32(to, head), ps2::st32(to + 4u, end);
    ps2::st32(end, to), ps2::st32(head + 4u, to);
    ps2::st16(screen + 0x1Cu, static_cast<std::uint16_t>(guest::rd<std::int16_t>(screen + 0x1Cu) + 1));  // NumObjects
}

// The screen's objects found, players 3 / 4's made when they are not in its list (the first time, or the front end's data was loaded again),
// all of them placed: a row every L.row_step. With the list closed only (it holds the objects' y).
bool build(ps2::Cpu &c) {
    const std::uint32_t screen = find_screen(c);
    if (!screen) return false;
    read_looks();
    for (std::uint32_t id = kLabel3; id < kTexts; ++id) ps2::st8(kWords + (id - kLabel3) * kSlot, 0);  // (our words: made again when asked for)
    Objects o;
    bool ours = false;
    each_object(screen, [&](std::uint32_t a) {
        if (a == kOurs) ours = true;
        if (guest::rd<std::uint8_t>(a + 0x28u) != 1u) return;  // ObjectType: a text
        const std::uint32_t hash = guest::rd<std::uint32_t>(a + 0x08u), id = guest::rd<std::uint32_t>(a + 0x60u);
        if (hash - kItem1 < static_cast<std::uint32_t>(kRows)) o.item[hash - kItem1] = a;
        for (int p = 0; p < 4; ++p) {
            if (hash == kNameText[p]) o.name[p] = a;
            if (hash == kGenderText[p]) o.gender[p] = a;
        }
        for (int k = 0; k < 2; ++k) {
            if (id == kLabelText[k]) o.label[k] = a;
            if (id == kLabel3 + static_cast<std::uint32_t>(k)) o.label[2 + k] = a;
            if (hash - kLetter[k] < 7u) o.letter[k][hash - kLetter[k]] = a;
        }
    });
    if (!ours) {
        for (int j = 0; j < 4; ++j)
            if (!o.item[j]) return false;
        for (int k = 0; k < 2; ++k)
            if (!o.label[k] || !o.name[k] || !o.gender[k]) return false;
        const auto at = [](std::uint32_t i) { return kOurs + i * kOursSize; };
        for (std::uint32_t j = 0; j < 4u; ++j) {  // MENUITEM_5 .. _8: "Name" / "Gender" (the words by the game's language ids, copied)
            char name[24];
            std::snprintf(name, sizeof name, "MENUITEM_%u", 5u + j);
            copy_text(screen, o.item[j & 1u], at(j), kItem1 + 4u + j, name);
            o.item[4u + j] = at(j);
        }
        for (std::uint32_t k = 0; k < 2u; ++k) {
            copy_text(screen, o.label[k], at(4u + k), kLabel[2u + k], k ? "PLAYER4_LABEL" : "PLAYER3_LABEL");
            ps2::st32(at(4u + k) + 0x60u, kLabel3 + k);
            copy_text(screen, o.name[k], at(6u + k), kNameText[2u + k], k ? "P4NAME" : "P3NAME");
            copy_text(screen, o.gender[k], at(8u + k), kGenderText[2u + k], k ? "P4_GENDER" : "P3_GENDER");
            o.label[2u + k] = at(4u + k), o.name[2u + k] = at(6u + k), o.gender[2u + k] = at(8u + k);
        }
        std::fprintf(stderr, "[names] the Player Names screen: the rows of players 3 and 4 added\n");
    }
    if (!o.all()) return false;
    for (int p = 0; p < 4; ++p) {
        const float y = L.top_y + static_cast<float>(2 * p) * L.row_step;
        ps2::st32(o.label[p] + 0x08u, kLabel[p]);
        set_y(o.item[2 * p], y), set_y(o.item[2 * p + 1], y + L.row_step), set_y(o.label[p], y);
        set_y(o.name[p], y + L.name_down), set_y(o.gender[p], y + L.row_step + L.gender_down);
        set_x(o.item[2 * p], L.item_x), set_x(o.item[2 * p + 1], L.item_x), set_x(o.label[p], L.label_x);
        set_x(o.name[p], L.value_x), set_x(o.gender[p], L.value_x);
        set_visible(o.name[p], true);
        if (p < 2)
            for (std::uint32_t i = 0; i < 7u; ++i) set_y(o.letter[p][i], y + L.name_down), set_x(o.letter[p][i], L.value_x < 0.0f ? -1.0f : L.value_x + static_cast<float>(i) * L.letter_step);
    }
    for (int k = 0; k < 2; ++k) ps2::st8(o.label[2 + k] + 0x2Bu, 5);  // (their words may be the file's new ones)
    g_obj = o;
    return true;
}

std::string shown_name(int p) { return p >= 2 ? (load(), g.name[p - 2]) : guest_string(slot(p) + kName, kNameSize - 1u); }
int shown_gender(int p) { return p >= 2 ? (load(), g.gender[p - 2]) : ps2::ld8(slot(p) + kGender); }
// a name text (as the game's constructor prints its two: FlailerPrintf(screen, P1NAME, "%s", name))
void show_name(ps2::Cpu &c, int p) {
    put(kFormat, "%s", 4);
    put(kLine, shown_name(p), 0x10);
    call(c, game::FlailerPrintf, {kScreen, kNameText[p], kFormat, kLine});
}
void show_names(ps2::Cpu &c) {
    for (int p = 0; p < 4; ++p) show_name(c, p);
}
// NameEntry::RedrawGenders, for the four
void show_genders() {
    for (int p = 0; p < 4; ++p) {
        const int v = shown_gender(p);
        set_language(g_obj.gender[p], v == 0 ? kMale : v == 1 ? kFemale : 0u);
    }
}

// The list open for this visit (the screen's first message): false when the screen is not ours to scroll
bool ready(ps2::Cpu &c) {
    if (native::scroll_list::is_open(kList)) return true;
    if (g_failed) return false;
    if (!build(c)) {
        g_failed = true;
        std::fprintf(stderr, "[names] the Player Names screen is not as expected: no rows for players 3 / 4\n");
        return false;
    }
    native::scroll_list::Setup s;
    s.screen = kScreen;
    for (std::uint32_t r = 0; r < static_cast<std::uint32_t>(kRows); ++r) s.rows.push_back(kItem1 + r);
    for (int p = 0; p < 4; ++p) s.with.insert(s.with.end(), {kLabel[p], kNameText[p], kGenderText[p]});
    for (int k = 0; k < 2; ++k)
        for (std::uint32_t i = 0; i < 7u; ++i) s.with.push_back(kLetter[k] + i);
    s.clipped = {kLeftArrow, kRightArrow};
    s.top = kItem1, s.bottom = kItem1 + static_cast<std::uint32_t>(L.places - 1);
    // the arrows between the players' names at the left and the rows; the region over the panel's seven places
    s.look.arrow_x = L.arrow_x, s.look.up_y = L.top_y + L.up_down, s.look.down_y = L.top_y + static_cast<float>(L.places - 1) * L.row_step + L.down_down;
    s.look.clip_x = L.clip_x, s.look.clip_y = L.top_y - L.clip_up, s.look.clip_w = L.clip_w, s.look.clip_h = static_cast<float>(L.places) * L.row_step - L.clip_short;
    if (!native::scroll_list::open(c, kList, s)) {
        g_failed = true;
        return false;
    }
    g_edit = -1, g_sync = 0;
    show_names(c);
    show_genders();
    return true;
}

// the game's handler, from ours
void original(ps2::Cpu &c) {
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_inside = true;
        ps2::call(c, game::NameEntry_HandleEvent, 32);
        g_inside = false;
    }
    c.r[31] = ra;
}
// The game's handler for row r's message as its slot's row: the item's name the slot's; players 3 / 4 in the profile's slots and the port
// the slot's for the call.
void as_slot(ps2::Cpu &c, std::uint32_t data, int r) {
    const int p = r / 2, k = p % 2;
    const std::uint32_t item = ps2::ld32(data), port = ps2::ld32(data + 4u);
    ps2::st32(data, kItem1 + static_cast<std::uint32_t>(2 * k + (r & 1)));
    if (p >= 2) ps2::st32(data + 4u, static_cast<std::uint32_t>(k)), swap_in();
    original(c);
    if (p >= 2 && swap_out()) g.touched = true, g_dirty = true;
    ps2::st32(data, item), ps2::st32(data + 4u, port);
}
// the slot's letters under player p's name (players 3 / 4: a pair of players lower than the slot's own)
void move_letters(int p, float dy) {
    if (p < 2) return;
    for (std::uint32_t i = 0; i < 7u; ++i) native::scroll_list::shift(kList, kLetter[p % 2] + i, dy);
}
void end_edit(ps2::Cpu &c) {
    const int p = g_edit;
    g_edit = -1, g_sync = 0;
    if (p < 0) return;
    move_letters(p, -(4.0f * L.row_step));
    for (int q = 0; q < 4; ++q) set_visible(g_obj.name[q], true);
    show_names(c);  // (the game's text holds what was typed for the slot: every name as it is kept)
    native::scroll_list::window(c, kList, 0.0f, 0.0f);
    if (logging()) std::fprintf(stderr, "[names] the keyboard closed: player %d is \"%s\"\n", p + 1, shown_name(p).c_str());
}

// The looks file was written again: the list closed (its objects back where they stood), everything placed by the new values, the list open
// again with the lit row in its places.
std::uint32_t g_item = 0;  // the lit row's item
void relayout(ps2::Cpu &c) {
    native::scroll_list::close(c, kList);
    g_failed = false;
    if (!ready(c)) return;
    if (g_item) native::scroll_list::show(c, kList, g_item);
    std::fprintf(stderr, "[names] the Player Names screen laid out again by the looks file\n");
}

// void NameEntry::HandleEvent(NameEntry *this, ScreenMessage msg, ScreenCallbackData *d)   (d: ItemHash +0, Port +4, Param +8, Noise +0xC)
bool name_entry_event(ps2::Cpu &c) {
    if (g_inside || !on()) return false;
    const std::uint32_t self = c.r[4].w[0], msg = c.r[5].w[0], data = c.r[6].w[0];
    if (!self || ps2::ld32(self + 4u) != kScreen || !ready(c)) return false;
    if (msg == kTick) native::scroll_list::event(c, kList, msg, data);
    if (ps2::ld32(self) != 0u) {  // NAME_ENTRY_KEYPAD: the game's keyboard, for the slot
        const int p = g_edit, k = p & 1;
        if (p < 0) return false;
        if (p >= 2) {
            // "slot 0 by controller 1, slot 1 by controller 2" (tKeyboard::PlayerRight) answered for the controller that opened it
            const bool pad = data && (msg == kSelect || (msg >= kLeft && msg <= 10u) || msg == 15u || msg == 16u || msg == kBack);
            const std::uint32_t port = pad ? ps2::ld32(data + 4u) : 0u;
            if (pad) ps2::st32(data + 4u, static_cast<std::uint32_t>(port == g_typist ? k : k ^ 1));
            swap_in();
            original(c);
            if (swap_out()) g.touched = true, g_dirty = true;
            if (pad) ps2::st32(data + 4u, port);
            // (the keyboard hides and prints the slot's name text: that is player 1 / 2's, who is not typing)
            if (msg != kTick && ps2::ld32(self) != 0u) show_name(c, k), set_visible(g_obj.name[k], true);
        } else {
            original(c);
        }
        if (ps2::ld32(self) == 0u) {
            end_edit(c);
        } else if (msg == kTick && g_sync > 0) {  // the row is still on its way up: the letters' bar after it
            --g_sync;
            call(c, game::tKeyboard_SyncEditWithDisplay, {self + 8u});
        }
        return true;
    }
    if (g_edit >= 0) end_edit(c);
    if (msg == kTick && native::scroll_list::tune_changed()) relayout(c);
    if (msg == kHighlight && data) g_item = ps2::ld32(data);
    if (msg == kHighlight || msg == kUp || msg == kDown) native::scroll_list::event(c, kList, msg, data);
    if (msg == kBack) {  // the screen is left: the game's own, the profile as it is; ours saved as the game saves its two
        if (g_dirty) g_dirty = false, native::save_file::autosave("players 3 / 4's names");
        return false;
    }
    if (!data || !(msg == kSelect || msg == kHighlight || msg == kLeft || msg == kRight)) return false;
    const std::uint32_t item = ps2::ld32(data);
    if (item - kItem1 >= static_cast<std::uint32_t>(kRows)) return false;
    const int r = static_cast<int>(item - kItem1), p = r / 2;
    const bool gender = (r & 1) != 0;
    if (msg == kHighlight) {  // as the game's for its four: the row's zoom, the value lit and the arrows beside a gender, the line under the menu
        const std::uint32_t value = gender ? kGenderText[p] : 0u;
        call(c, game::tHighlightAnimation_SetCurrentMenuItem, {self + 0x104u, item});
        call(c, game::tHighlightAnimation_SetCurrentMenuItem, {self + 0x124u, value});
        call(c, game::tLeftRightArrowScroll_SetCurrentItem, {self + 0x144u, value});
        call(c, game::tAnimatedBlurb_NewText, {self + 0x164u, r < 4 ? kRowBlurb + static_cast<std::uint32_t>(r) : kBlurb3 + static_cast<std::uint32_t>(r - 4)});
        return true;
    }
    if (gender) {  // the game's ChangeGender for the slot (its sound; Cross: none), then the four words as they are kept
        const int before = shown_gender(p);
        as_slot(c, data, r);
        show_genders();
        if (p >= 2 && msg != kSelect && shown_gender(p) != before) call(c, game::tHighlightAnimation_SetCurrentMenuItem, {self + 0x124u, kGenderText[p]});
        return true;
    }
    if (msg != kSelect) return true;  // (Left / Right on a name: nothing, as the game's)
    // Cross on a name: the game's keyboard for the slot. It opens for player 1 / 2's own controller only (MaybeActivateKeyboard); then the
    // row first comes above the keyboard's panel and the slot's letters under this player's name.
    const std::uint32_t port = ps2::ld32(data + 4u);
    if (p >= 2 || port == static_cast<std::uint32_t>(p)) {
        native::scroll_list::window(c, kList, L.top_y + static_cast<float>(L.keyboard_places - 1) * L.row_step, L.top_y + static_cast<float>(L.keyboard_places) * L.row_step);
        native::scroll_list::show(c, kList, item);
        move_letters(p, (4.0f * L.row_step));
    }
    as_slot(c, data, r);
    if (ps2::ld32(self) != 0u) {
        g_edit = p, g_typist = port, g_sync = 60;
        if (p >= 2) set_visible(g_obj.name[p], false), set_visible(g_obj.name[p % 2], true);
        if (logging()) std::fprintf(stderr, "[names] the keyboard opened for player %d (controller %u)\n", p + 1, port + 1u);
    } else if (p >= 2 || port == static_cast<std::uint32_t>(p)) {
        move_letters(p, -(4.0f * L.row_step));
        native::scroll_list::window(c, kList, 0.0f, 0.0f);
    }
    return true;
}

}  // namespace

void menu_ctor(ps2::Cpu &c) {
    if (!on()) return;
    // (any screen's menu built: the Player Names screen was left, or is built anew - its list closed, its objects back where they stood)
    if (native::scroll_list::is_open(kList)) native::scroll_list::close(c, kList);
    const std::uint32_t parent = c.r[5].w[0];
    if (!parent || guest::rd<std::uint32_t>(parent + 0x14u) != kScreen) return;  // FlailerScreen::ScreenHash
    g_edit = -1, g_sync = 0, g_in = false;
    g_failed = !build(c);  // (before FlailerMenu looks for its items: MENUITEM_5 .. _8 are in the list)
    if (g_failed) std::fprintf(stderr, "[names] the Player Names screen is not as expected: no rows for players 3 / 4\n");
}

std::uint32_t text(ps2::Cpu &c, std::uint32_t id) {
    if (g_asking || !on() || id < kLabel3 || id >= kTexts) return 0;
    const std::uint32_t at = kWords + (id - kLabel3) * kSlot;
    if (ps2::ld8(at)) return at;  // (made once)
    // the game's own text with its player's number made ours ("Player 1" -> "Player 3", "Enter name for Player 2." -> "... Player 4.")
    const auto renumbered = [&](std::uint32_t of, char from, const char *fallback) {
        g_asking = true;
        std::string s = guest_string(call(c, game::GetTranslatedString, {of}), kSlot - 1u);
        g_asking = false;
        const std::size_t digit = s.rfind(from);
        if (digit == std::string::npos) return std::string(fallback);
        s[digit] = static_cast<char>(from + 2);
        return s;
    };
    std::string s;
    if (id == kLabel3) s = L.label3.empty() ? renumbered(kLabelText[0], '1', "Player 3") : L.label3;
    else if (id == kLabel4) s = L.label4.empty() ? renumbered(kLabelText[1], '2', "Player 4") : L.label4;
    else s = renumbered(kRowBlurb + (id - kBlurb3), id < kBlurb3 + 2u ? '1' : '2', id < kBlurb3 + 2u ? "Player 3." : "Player 4.");
    put(at, s, kSlot);
    return at;
}

}  // namespace native::player_names

namespace native::players {

std::string name_of(int local_player) {
    if (local_player < 0 || local_player >= kMaxPlayers) return std::string();
    if (local_player >= 2) {
        native::player_names::load();
        return native::player_names::g.name[local_player - 2];
    }
    // (the profile's: Fred.FrontendPlayers[n].mPlayerSettings.PlayerName; the same letters the game takes for its own HUD and tables)
    std::string s;
    for (std::uint32_t i = 0; i + 1 < native::player_names::kNameSize; ++i) {
        const char ch = static_cast<char>(ps2::ld8(native::player_names::slot(local_player) + native::player_names::kName + i));
        if (!ch) break;
        if (ch < 0x20 || ch > 0x7E) return native::player_names::default_name(local_player);
        s += ch;
    }
    return s.empty() ? native::player_names::default_name(local_player) : s;
}

void put_name(int n, std::uint32_t settings) {
    if (n < 2 || n >= kMaxPlayers) return;
    native::player_names::load();
    const std::string &name = native::player_names::g.name[n - 2];
    for (std::uint32_t i = 0; i < native::player_names::kNameSize; ++i)
        ps2::st8(settings + native::player_names::kName + i, i < name.size() && i + 1 < native::player_names::kNameSize ? static_cast<std::uint8_t>(name[i]) : 0);
    ps2::st8(settings + native::player_names::kGender, static_cast<std::uint8_t>(native::player_names::g.gender[n - 2]));
}

}  // namespace native::players

NFS_NATIVE(game::NameEntry_HandleEvent_hook, "NameEntry::HandleEvent", native::player_names::name_entry_event);
