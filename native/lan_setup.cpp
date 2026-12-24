// LAN play, the host's options in the game's own design (the lead, 2026-12-21: "the exact same design/design language/feel/look as the game";
// "Host ... goes into the same screen where the Challenge screens used to go ... new ones like track select being host or vote").
//
// Host Game (lan_menu.cpp's page) opens the game's "Single Race Setup" (SingleRaceSetup, a RaceSetupBaseClass: becop_roles.cpp's header has the
// screen's shape). Before its BuildMenu three rows of ours are appended to its Changeables, as Be A Cop's Player n rows are: Track Select (Host /
// Vote), Car Class (Any, E .. A), Max Players (2 - 16: the session's; this device's own are the LAN Play page's count, lan_menu.cpp), with
// RaceSetupBaseClass::MaybeChangeOpponentGrid / RefreshOpponentGrid as their functions (hooked
// by race_choices.cpp, which hands our rows here by their value). The game shows, scrolls, highlights and animates them as its own rows.
// The values live in the reserve (kLanTexts): kTag | row << 8 | value, so the refresh (which gets the value only) knows the row.
// Then the game's own car select and track select; at FrontendDatabase::StartRace the lobby opens instead of the race (lan_menu.cpp host_race).

#include "lan_setup.hpp"

#include "car_classes.hpp"
#include "game/game.hpp"
#include "lan_lobby_cars.hpp"
#include "lan_menu.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <iterator>
#include <vector>
#include <utility>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

namespace native::lan_setup {

namespace {

constexpr int kRows = 3;  // 0 Track Select, 1 Car Class, 2 Max Players (the session's)
constexpr std::uint32_t kValueStep = 32u;  // a row's values' language ids (Max Players has 2 .. 16)
constexpr std::uint32_t kValues = native::modern_memory::kLanTexts, kWords = kValues + 0x40u;  // the words: 0x40 a line
constexpr std::uint32_t kTag = 0x4C4E0000u;                                                    // "LN" | row << 8 | value
constexpr std::uint32_t kNameText = 0x7F0F0040u, kTipText = 0x7F0F0048u, kValueText = 0x7F0F0100u;  // our language ids (+ row; values + row * kValueStep + value)
constexpr std::uint32_t kItemSize = 0x2Cu;
bool g_caps = false;
// the lobby on this screen: every row is ours (the game's five rewritten, more appended): the row's value kValues[8 + row] = kTag | (0x80 + row) << 8
constexpr std::uint32_t kBlankText = 0x7F0F0060u, kLobbyTip = 0x7F0F0061u, kTitleText = 0x7F0F0062u, kRowName = 0x7F0F0070u, kRowValue = 0x7F0F0078u;  // (+ row)
constexpr std::uint32_t kMaxText = 0x7F0F0063u;  // "Max" (the Opponents row: refresh_max)
constexpr std::uint32_t kOpponentTypeText = 30003u;  // the name of the game's Opponent Type row (SingleRaceSetup's constructor: 30002 opponents, 30003, 30005 boost, 30006 traffic, 30101 damage)
int g_rows = 0;
std::string g_last[17];  // the words last given to the rows' names (0 ..), values (8 ..) and the title (16)
constexpr int kLobbyValue = 8;
bool g_lobby = false;
std::uint32_t g_panel = 0, g_panel_scale = 0;
std::vector<std::uint32_t> g_hidden;  // the row shades hidden while the lobby is up  // the panel's bitmap while it shows the map picture in the movie's place
std::vector<std::pair<std::uint32_t, std::uint8_t>> g_layers;  // the backdrop objects moved behind the cars: object, its own layer
std::uint32_t g_self = 0;
std::uint32_t g_grayed = 0;  // the rows grayed by us (bit = row): a joiner's Start Race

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
std::string guest_string(std::uint32_t at, std::uint32_t max = 0x40u) {
    std::string s;
    for (std::uint32_t i = 0; at && i < max; ++i) {
        const char ch = static_cast<char>(ps2::ld8(at + i));
        if (!ch) break;
        s += ch;
    }
    return s;
}
std::uint32_t put(std::uint32_t line, std::string s, bool caps, std::uint32_t room = 0x40u) {
    const std::uint32_t at = kWords + 0x40u * line;
    if (caps)
        for (char &ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    for (std::uint32_t i = 0; i < room; ++i) ps2::st8(at + i, i < s.size() && i < room - 1u ? static_cast<std::uint8_t>(s[i]) : 0);
    return at;
}
// a text object's words (its String +0x64, MaxChars +0x54, LanguageID +0x60, DirtyFlag +0x2B), when they are not these already
void set_words(std::uint32_t text, const std::string &words) {
    const std::uint32_t room = std::min<std::uint32_t>(ps2::ld32(text + 0x54u), 0x9Cu);
    if (!room) return;
    bool same = ps2::ld32(text + 0x60u) == 0;
    for (std::uint32_t k = 0; same && k < room; ++k) {
        const std::uint8_t want = k < words.size() && k < room - 1u ? static_cast<std::uint8_t>(words[k]) : 0;
        same = ps2::ld8(text + 0x64u + k) == want;
        if (!want) break;
    }
    if (same) return;
    for (std::uint32_t k = 0; k < room; ++k) ps2::st8(text + 0x64u + k, k < words.size() && k < room - 1u ? static_cast<std::uint8_t>(words[k]) : 0);
    ps2::st32(text + 0x60u, 0);
    ps2::st8(text + 0x2Bu, 1);
}
std::uint32_t object(std::uint32_t screen, std::uint32_t hash) {
    const std::uint32_t head = screen + 0x20u;
    int n = 0;
    for (std::uint32_t o = ps2::ld32(head); o && o != head && n < 512; o = ps2::ld32(o), ++n)
        if (ps2::ld32(o + 0x08u) == hash) return o;
    return 0;
}

int lo(int row) { return row == 2 ? 2 : 0; }
int hi(int row) { return row == 0 ? 1 : row == 1 ? native::car_classes::kCount : 16; }  // (Max Players: 16 since 2026-12-22 - four on a device, the lobby's list holds four devices for now)
int get(int row) {
    const std::uint32_t v = ps2::ld32(kValues + 4u * static_cast<std::uint32_t>(row));
    if ((v & 0xFFFFFF00u) != (kTag | static_cast<std::uint32_t>(row) << 8)) return row == 2 ? 4 : 0;
    return static_cast<int>(v & 0xFFu);
}
void set(int row, int v) {
    ps2::st32(kValues + 4u * static_cast<std::uint32_t>(row), kTag | static_cast<std::uint32_t>(row) << 8 | static_cast<std::uint32_t>(v));
    native::lan_menu::host_option(row, row == 1 ? v - 1 : v);  // (the class: -1 Any, 0 E .. 6 A)
}
std::string value_words(int row, int v) {
    if (row == 0) return v ? "Vote" : "Host";
    if (row == 1) return v == 0 ? "Any" : std::string("Class ") + native::car_classes::kNames[v - 1];
    return std::to_string(v);
}

}  // namespace

// void RaceSetupBaseClass::BuildMenu(RaceSetupBaseClass *, char *screen_name), at its entry
void build_menu(ps2::Cpu &c) {
    if (!native::modern_mode::on() || guest_string(c.r[5].w[0]) != "Single Race Setup") return;
    const std::uint32_t self = c.r[4].w[0], head = self + 4u, first = ps2::ld32(head);
    if (!first || first == head) return;  // (no row of the game's to take the member pointers' form from)
    g_lobby = false;
    native::lan_menu::setup_built();  // (Back out of the game's Select Track / Select Car to this screen: out of the session first)
    if (native::lan_menu::lobby_open()) {
        // the lobby: the game's rows become ours, to the lobby's number of rows (a row too many is taken off the list: 0x2C bytes of the front
        // end's memory stay taken until it closes)
        const int rows = std::clamp(native::lan_menu::screen_rows(), 1, 8);
        std::uint32_t form[4];
        for (std::uint32_t i = 0; i < 4; ++i) form[i] = ps2::ld32(first + 0x18u + 4u * i);
        int row = 0;
        for (std::uint32_t at = ps2::ld32(head); row < 8; ++row) {
            std::uint32_t item = at != head ? at : 0u;
            if (item) at = ps2::ld32(item);
            if (row >= rows) {
                if (!item) break;
                const std::uint32_t next = ps2::ld32(item), prev = ps2::ld32(item + 4u);
                ps2::st32(prev, next), ps2::st32(next + 4u, prev);
                continue;
            }
            if (!item) {
                item = call(c, game::bMalloc, {kItemSize, 0u, 0u, 0x10u});
                if (!item) break;
                const std::uint32_t last = ps2::ld32(head + 4u);
                ps2::st32(last, item), ps2::st32(head + 4u, item);
                ps2::st32(item, head), ps2::st32(item + 4u, last);
            }
            const std::uint32_t value = kValues + 4u * static_cast<std::uint32_t>(kLobbyValue + row);
            ps2::st32(value, kTag | static_cast<std::uint32_t>(0x80 + row) << 8);
            ps2::st32(item + 0x08u, 0), ps2::st32(item + 0x0Cu, 0);
            ps2::st32(item + 0x10u, kBlankText), ps2::st32(item + 0x14u, value);
            for (std::uint32_t i = 0; i < 4; ++i) ps2::st32(item + 0x18u + 4u * i, form[i]);
            ps2::st32(item + 0x1Cu, game::RaceSetupBaseClass_MaybeChangeOpponentGrid);
            ps2::st32(item + 0x24u, game::RaceSetupBaseClass_RefreshOpponentGrid);
            ps2::st32(item + 0x28u, kLobbyTip);
        }
        g_lobby = true, g_self = self, g_rows = rows;
        for (std::string &s : g_last) s = "\x01";
        native::lan_menu::on_screen(true);
        std::fprintf(stderr, "[lan] the lobby on the game's screen: %d rows\n", rows);
        return;
    }
    if (!native::lan_menu::hosting()) return;
    // our words in the case of the screen's own
    const std::string label = guest_string(call(c, game::GetTranslatedString, {ps2::ld32(first + 0x10u)}));
    g_caps = !label.empty();
    for (char ch : label)
        if (std::islower(static_cast<unsigned char>(ch))) g_caps = false;
    int count = 0;
    for (std::uint32_t at = ps2::ld32(head); at && at != head && count < 16; at = ps2::ld32(at)) ++count;
    // (the lead, 2026-12-23: "opponent type will be random" - the game's Opponent Type row leaves the host's list, as its own two-player setup
    // has none; the race's cars are always random: lan_menu.cpp make_race. 0x2C bytes of the front end's memory stay taken until it closes)
    for (std::uint32_t at = ps2::ld32(head); at && at != head; at = ps2::ld32(at))
        if (ps2::ld32(at + 0x10u) == kOpponentTypeText && at != first) {
            const std::uint32_t next = ps2::ld32(at), prev = ps2::ld32(at + 4u);
            ps2::st32(prev, next), ps2::st32(next + 4u, prev);
            --count;
            break;
        }
    for (int row = 0; row < kRows && count < 8; ++row, ++count) {
        set(row, get(row));
        const std::uint32_t item = call(c, game::bMalloc, {kItemSize, 0u, 0u, 0x10u});
        if (!item) break;
        for (std::uint32_t i = 0; i < kItemSize; i += 4) ps2::st32(item + i, 0);
        ps2::st32(item + 0x10u, kNameText + static_cast<std::uint32_t>(row));
        ps2::st32(item + 0x14u, kValues + 4u * static_cast<std::uint32_t>(row));
        for (std::uint32_t i = 0; i < 0x10u; i += 4) ps2::st32(item + 0x18u + i, ps2::ld32(first + 0x18u + i));  // the game's form
        ps2::st32(item + 0x1Cu, game::RaceSetupBaseClass_MaybeChangeOpponentGrid);
        ps2::st32(item + 0x24u, game::RaceSetupBaseClass_RefreshOpponentGrid);
        ps2::st32(item + 0x28u, kTipText + static_cast<std::uint32_t>(row));
        const std::uint32_t last = ps2::ld32(head + 4u);  // at the list's end
        ps2::st32(last, item), ps2::st32(head + 4u, item);
        ps2::st32(item, head), ps2::st32(item + 4u, last);
    }
    std::fprintf(stderr, "[lan] the host's setup: %d rows (ours: Track Select %s, Car Class %s, Max Players %d)\n", count, value_words(0, get(0)).c_str(), value_words(1, get(1)).c_str(), get(2));
}

// RaceSetupBaseClass::MaybeChangeOpponentGrid(RaceSetupBaseClass *, int direction, int *value)
bool change(ps2::Cpu &c) {
    const std::uint32_t value = c.r[6].w[0];
    if (value >= kValues + 4u * kLobbyValue && value < kValues + 4u * (kLobbyValue + 8) && native::modern_mode::on()) {  // a row of the lobby
        native::lan_menu::screen_event(static_cast<int>((value - kValues) / 4u) - kLobbyValue, static_cast<std::int32_t>(c.r[5].w[0]) < 0 ? -1 : 1);
        c.r[2].sd[0] = 1;
        return true;
    }
    if (value < kValues || value >= kValues + 4u * kRows || !native::modern_mode::on()) return false;
    const int row = static_cast<int>((value - kValues) / 4u), dir = static_cast<std::int32_t>(c.r[5].w[0]) < 0 ? -1 : 1;
    int v = get(row) + dir;
    if (v < lo(row)) v = hi(row);
    if (v > hi(row)) v = lo(row);
    set(row, v);
    c.r[2].sd[0] = 1;
    return true;
}

// RaceSetupBaseClass::RefreshOpponentGrid(RaceSetupBaseClass *, int value, int value_object)
bool refresh(ps2::Cpu &c) {
    const std::uint32_t value = c.r[5].w[0];
    if ((value & 0xFFFF0000u) != kTag || !native::modern_mode::on()) return false;
    const std::uint32_t row = value >> 8 & 0xFFu, v = value & 0xFFu;
    if (row >= 0x80u) return true;  // (the lobby's: setup_event writes its words)
    if (row >= kRows) return false;
    call(c, game::FlailerSetLanguageID, {ps2::ld32(c.r[4].w[0]), c.r[6].w[0], kValueText + row * static_cast<std::uint32_t>(kValueStep) + v});
    return true;
}
// RefreshOpponentGrid(this, value, item) of the game's Opponents row while hosting, the choice "Max" (race_choices.cpp): the word in the number's place
bool refresh_max(ps2::Cpu &c) {
    call(c, game::FlailerSetLanguageID, {ps2::ld32(c.r[4].w[0]), c.r[6].w[0], kMaxText});
    return true;
}

// GetTranslatedString(id): our rows' names, tool tips and values
std::uint32_t text(ps2::Cpu &, std::uint32_t id) {
    static const char *const kNames[kRows] = {"Track Select", "Car Class", "Max Players"};
    static const char *const kTips[kRows] = {"The host picks the track, or every player votes for one.", "The cars the players may pick: any, or one class only.",
                                             "How many players this game holds, on all devices."};
    if (id == kBlankText) return put(20u, "", false);
    if (id == kMaxText) return put(21u, "Max", g_caps);
    if (id == kTitleText) return put(26u, native::lan_menu::shown_now().title, false);
    if (id >= kRowName && id < kRowName + 16u) {  // a row of the lobby: its name, its value
        const auto &p = native::lan_menu::shown_now();
        const std::size_t r = (id - kRowName) & 7u;
        const auto &from = id >= kRowValue ? p.values : p.rows;
        return put(28u + (id - kRowName), r < from.size() ? from[r] : "", false);
    }
    if (id == kLobbyTip) {
        const auto &p = native::lan_menu::shown_now();
        return put(24u, p.help.empty() ? p.help2 : p.help2.empty() ? p.help : p.help + "   " + p.help2, false, 0x80u);
    }
    if (id >= kNameText && id < kNameText + kRows) return put(id - kNameText, kNames[id - kNameText], g_caps);
    if (id >= kTipText && id < kTipText + kRows) return put(4u + (id - kTipText) * 2u, kTips[id - kTipText], false);  // (two lines' room each)
    if (id >= kValueText && id < kValueText + static_cast<std::uint32_t>(kRows * kValueStep)) {
        const int row = static_cast<int>((id - kValueText) / kValueStep), v = static_cast<int>((id - kValueText) % kValueStep);
        return put(12u + static_cast<std::uint32_t>(row), value_words(row, v), g_caps);
    }
    return 0;
}

// void SingleRaceSetup::Callback(ScreenMessage msg, ScreenCallbackData *d), at its entry: while the screen is the lobby's, its buttons are the
// lobby's (Cross: the row's; Triangle: back to the game's Select Car, still in the session - lan_menu.cpp screen_back), and at every tick the
// lobby's rows are written into the rows' objects
bool setup_event(ps2::Cpu &c) {
    if (!g_lobby) {
        // the host's setup screen (not the lobby's): made as one player's whatever this device's player count (the LAN Play page's) is (SCREEN_ACTIVATE: the
        // constructor's rows go by Fred.NumPlayerCars); at MENUITEM_SELECT the game picks "Select Car" / "Select Car2P" by it - this device's players
        if (native::modern_mode::on() && native::lan_menu::hosting() && !native::lan_menu::lobby_open() && (c.r[4].w[0] == 11u || c.r[4].w[0] == 1u))
            native::lan_menu::host_page(c.r[4].w[0] == 1u);
        return false;
    }
    const std::uint32_t msg = c.r[4].w[0], d = c.r[5].w[0], head = g_self + 4u;
    if (msg == 11u) return false;
    if (msg == 12u) {  // SCREEN_UNACTIVATE
        g_lobby = false, native::lan_menu::on_screen(false);
        {  // (a row grayed by us: as the game has it again - the next to use this screen may be a host)
            int row = 0;
            for (std::uint32_t at = ps2::ld32(g_self + 4u); at && at != g_self + 4u && row < 8; at = ps2::ld32(at), ++row)
                if ((g_grayed >> row & 1u) && ps2::ld32(at + 0x08u)) call(c, game::GrayMenuItem, {ps2::ld32(at + 0x08u), 1u, ps2::ld32(g_self)});
            g_grayed = 0;
        }
        native::lan_lobby_cars::close(c);
        for (const auto &[o, z] : g_layers) ps2::st8(o + 0x2Au, z), ps2::st8(o + 0x2Bu, 1);
        g_layers.clear();
        for (std::uint32_t o : g_hidden) ps2::st8(o + 0x29u, 1), ps2::st8(o + 0x2Bu, 1);
        g_hidden.clear();
        if (g_panel) ps2::st32(g_panel + 0x3Cu, g_panel_scale), ps2::st32(g_panel + 0x50u, 0xC3F0CAEFu), ps2::st32(g_panel + 0x54u, 0), ps2::st8(g_panel + 0x2Bu, 10), g_panel = 0;
        return false;
    }
    const auto row_of = [&](std::uint32_t hash) {
        int row = 0;
        for (std::uint32_t at = ps2::ld32(head); at && at != head && row < 8; at = ps2::ld32(at), ++row)
            if (ps2::ld32(at + 0x08u) == hash) return row;
        return -1;
    };
    if (msg == 1u) {  // MENUITEM_SELECT
        if (d) native::lan_menu::screen_event(row_of(ps2::ld32(d)), 0);
        return true;
    }
    if (msg == 4u && d) native::lan_menu::screen_lit(row_of(ps2::ld32(d)));  // MENUITEM_HIGHLIGHT
    if (msg == 17u) {  // SCREEN_BACK_BUTTON
        if (native::lan_menu::screen_back()) return false;
        if (d) ps2::st32(d + 8u, 0), ps2::st32(d + 12u, 0);
        return true;
    }
    if (msg != 18u) return false;  // SCREEN_TICK
    const std::uint32_t screen = call(c, game::FindFlailerScreen, {ps2::ld32(g_self)});
    if (!screen) return false;
    static const bool log = [] { const char *v = std::getenv("NFS_LAN_SCREEN_LOG"); return v && *v == '1'; }();
    static bool listed = false;
    if (log && !listed) {
        listed = true;
        const std::uint32_t list = screen + 0x20u;
        int n = 0;
        for (std::uint32_t o = ps2::ld32(list); o && o != list && n < 300; o = ps2::ld32(o), ++n)
            std::fprintf(stderr, "[lan] screen object %08X \"%s\" type %d visible %u z %d at %.0f %.0f language %08X room %u \"%s\"\n", ps2::ld32(o + 0x08u), guest_string(o + 0x10u, 24).c_str(),
                         ps2::ld8(o + 0x28u), ps2::ld8(o + 0x29u), static_cast<std::int8_t>(ps2::ld8(o + 0x2Au)), std::bit_cast<float>(ps2::ld32(o + 0x30u)), std::bit_cast<float>(ps2::ld32(o + 0x34u)),
                         ps2::ld32(o + 0x60u), ps2::ld32(o + 0x54u), guest_string(o + 0x64u, 40).c_str());
    }
    // (the players' cars, 2026-12-23) eDisplayFrame draws the front end's cars, then the screen's layers 24 .. 20; a layer's depth is
    // FlailerLayerToZConversionTable's: 20 .. 24 behind any 3D, 0 .. 19 in front of it. This screen's backdrop is on layers 5 .. 10 and
    // covered the cars: given the layers the Championship's event screen (147F8A59) has the same objects on, and put back when the
    // screen is left (the chunk is Single Race Setup's too). NFS_LAN_LOBBY_BACKDROP=0: as the screen has it; -<n>: a test
    static const int layer = [] { const char *v = std::getenv("NFS_LAN_LOBBY_BACKDROP"); return v ? std::atoi(v) : 1; }();
    if (layer < 0) {  // (a test: everything of the screen from layer -<n> up hidden - is the car under it?)
        const std::uint32_t list = screen + 0x20u;
        int n = 0;
        for (std::uint32_t o = ps2::ld32(list); o && o != list && n < 300; o = ps2::ld32(o), ++n)
            if (static_cast<std::int8_t>(ps2::ld8(o + 0x2Au)) >= -layer && ps2::ld8(o + 0x29u)) ps2::st8(o + 0x29u, 0), ps2::st8(o + 0x2Bu, 1);
    }
    static const bool movie_off = [] { const char *v = std::getenv("NFS_LAN_LOBBY_MOVIE"); return !(v && *v == '1'); }();
    if (layer > 0 && g_layers.empty()) {
        struct Row { std::uint32_t hash; int from, to; };
        static const Row kRows[] = {{0x2962C18Fu, 10, 24}, {0x631D1512u, 10, 24}, {0x00163CE5u, 8, 24},  // FADING_BP_OBJECT, MASTER_BP_OBJECT, GRID
                                    {0x6EB9985Du, 7, 23}, {0x67D295CAu, 5, 23}, {0x67D295CAu, 6, 22},     // the full-screen picture, the panel's shadow, the full-screen shadow
                                    {0x6EB9985Du, 6, 21}};                                                 // the panel's picture
        const std::uint32_t list = screen + 0x20u;
        int n = 0;
        for (std::uint32_t o = ps2::ld32(list); o && o != list && n < 300; o = ps2::ld32(o), ++n)
            for (const Row &r : kRows)
                if (ps2::ld32(o + 0x08u) == r.hash && ps2::ld8(o + 0x2Au) == static_cast<std::uint8_t>(r.from)) {
                    g_layers.push_back({o, static_cast<std::uint8_t>(r.from)});
                    ps2::st8(o + 0x2Au, static_cast<std::uint8_t>(r.to)), ps2::st8(o + 0x2Bu, 1);
                    // (the lead: "replace the background movie with the static one that the car above has") the panel's bitmap is the movie
                    // while its texture is PANELMOVIE (C3F0CAEF, RenderFlailerBitmap): the event screen's SPEED_TREE_BG (795A0667, the same
                    // texture pack) in it, as FlailerBitmapChunk::ChangeTexture does (TextureHash +0x50, pTextureInfo +0x54 = 0, DirtyFlag 10)
                    if (r.to == 21 && movie_off && ps2::ld32(o + 0x50u) == 0xC3F0CAEFu)
{  // (its height: the picture is 448 lines to the movie's, 0.864 of the scale keeps the panel's size)
                        g_panel = o, g_panel_scale = ps2::ld32(o + 0x3Cu);
                        std::fprintf(stderr, "[lan lobby] the panel: scale %.3f x %.3f\n", std::bit_cast<float>(ps2::ld32(o + 0x38u)), std::bit_cast<float>(g_panel_scale));
                        ps2::st32(o + 0x3Cu, std::bit_cast<std::uint32_t>(std::bit_cast<float>(g_panel_scale) * 0.864f));
                        ps2::st32(o + 0x50u, 0x795A0667u), ps2::st32(o + 0x54u, 0), ps2::st8(o + 0x2Bu, 10);
                    }
                    break;
                }
        std::fprintf(stderr, "[lan lobby] %zu backdrop objects behind the cars\n", g_layers.size());
    }
    // (the lead: "remove that Background shade that the text uses for this screen ... looks like black translucent lines") the shades of
    // the rows this screen does not have (MI_3_MASK .. MI_8_MASK, and the BOTTOM_MASK lines under row 2 and below) lay over the cars:
    // hidden while the lobby is up (each tick: the screen shows them again as the rows move), shown again on leaving
    if (layer > 0) {
        static const std::uint32_t kShades[] = {0x72DF3492u, 0x75345D33u, 0x778985D4u, 0x79DEAE75u, 0x7C33D716u, 0x7E88FFB7u};
        const std::uint32_t list = screen + 0x20u;
        int n = 0;
        for (std::uint32_t o = ps2::ld32(list); o && o != list && n < 300; o = ps2::ld32(o), ++n) {
            if (!ps2::ld8(o + 0x29u)) continue;
            const std::uint32_t hash = ps2::ld32(o + 0x08u);
            const bool shade = std::find(std::begin(kShades), std::end(kShades), hash) != std::end(kShades) ||
                               (hash == 0xAA5D7D3Fu && std::bit_cast<float>(ps2::ld32(o + 0x34u)) > 120.0f);
            if (!shade) continue;
            ps2::st8(o + 0x29u, 0), ps2::st8(o + 0x2Bu, 1);
            if (std::find(g_hidden.begin(), g_hidden.end(), o) == g_hidden.end()) g_hidden.push_back(o);
        }
    }
    const bool open = native::lan_menu::lobby_open();
    native::lan_lobby_cars::show(c, native::lan_menu::lobby_cars());  // (the players' cars: none outside the lobby's own list)
    if (open && std::clamp(native::lan_menu::screen_rows(), 1, 8) != g_rows) {  // (the list became the lobby, or the host's places are known now)
        native::lan_menu::screen_again(c);
        return true;
    }
    const auto &p = native::lan_menu::shown_now();
    // the words go by our language ids (the objects' own room is 6 - 11 letters): given again when they change
    const auto give = [&](std::uint32_t hash, std::uint32_t id, std::size_t slot, const std::string &words) {
        if (!hash || g_last[slot] == words) return;
        const std::uint32_t o = object(screen, hash);
        if (!o) return;
        g_last[slot] = words;
        ps2::st32(o + 0x60u, 0);
        call(c, game::FlailerSetLanguageID, {ps2::ld32(g_self), hash, id});
        ps2::st8(o + 0x2Bu, 1);
    };
    // (the lead, 2026-12-23: "I think it is easier to grey it out?") a joiner's Start Race row is there but not theirs: grayed the game's own
    // way, GrayMenuItem(item, 0, screen) (release 0016D198: FlailerMenuItem::ClearMenuItemState(1) - the item in GrayedR / G / B, and
    // FlailerMenu::MoveToNextItem / PrevItem step over an item whose State bit 0 is clear), each tick as the LAN Pause Menu's Restart
    // (lan_menu.cpp race_frame); 1: as it was (FlailerMenuItem::SetMenuItemState(1)) when the row is another's (the vote's, the start's)
    const int gray = open ? native::lan_menu::screen_gray_row() : -1;
    int row = 0;
    for (std::uint32_t at = ps2::ld32(head); at && at != head && row < 8; at = ps2::ld32(at), ++row) {
        const std::size_t r = static_cast<std::size_t>(row);
        give(ps2::ld32(at + 0x08u), kRowName + static_cast<std::uint32_t>(row), r, r < p.rows.size() ? p.rows[r] : "");
        give(ps2::ld32(at + 0x0Cu), kRowValue + static_cast<std::uint32_t>(row), 8u + r, r < p.values.size() ? p.values[r] : "");
        const bool want = row == gray, is = (g_grayed >> row & 1u) != 0;
        if (!ps2::ld32(at + 0x08u) || (!want && !is)) continue;
        call(c, game::GrayMenuItem, {ps2::ld32(at + 0x08u), want ? 0u : 1u, ps2::ld32(g_self)});
        g_grayed = want ? g_grayed | 1u << row : g_grayed & ~(1u << row);
    }
    give(0x5E9F4683u, kTitleText, 16u, p.title);  // CHALLENGE_TITLE
    if (const std::uint32_t o = object(screen, 0x75980CF0u))  // SCROLLING_TEXT: the line under the rows
        set_words(o, !open ? "Triangle: back" : p.help.empty() ? p.help2 : p.help2.empty() ? p.help : p.help + "   " + p.help2);
    return false;
}

}  // namespace native::lan_setup

NFS_NATIVE(game::SingleRaceSetup_Callback_hook, "SingleRaceSetup::Callback", native::lan_setup::setup_event);
