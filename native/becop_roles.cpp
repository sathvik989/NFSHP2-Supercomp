// H109 phase 7 (the lead's design, 2026-12-18, SPLIT_SCREEN_PLAN.md): Be A Cop for 2-4 players, each player a cop or a
// racer, chosen in the race options; the car select stays the game's own (a cop picks from the cops' pool, a racer from the
// regular one: frontend4.cpp; a racer may take a police car there, "a stolen patrol car", still a racer).
//
// The options: Be A Cop's challenge screen (BeACopChallengeSetup) goes to "Be The Cop Setup" (BeTheCopSetup, a
// RaceSetupBaseClass: up to 8 rows, MenuItemMap / LineNumberMap). Its constructor Attaches three ChangeableItems (Boost,
// Traffic, Damage: language id, tool tip, change / refresh member functions, the value's int) and BuildMenu shows one row per
// item (its label FlailerSetLanguageID(item's MenuItem, LanguageID), the value on its LineNumberMap object), the rest greyed
// and hidden; HandleMenuEvent's left / right call the item's change function (this, direction, int *value) and, when it says
// "changed", its refresh (this, *value, value object); the tool tip shows at the highlight.
// Ours (Modern, the moved tables, Fred.GameType Be A Cop, 2+ players): before the game's BuildMenu of that screen one item
// per player is appended, as Attach makes them (ChangeableItem 0x2C: Next +0, Prev +4, MenuItem +8, ChangeText +0xC,
// LanguageID +0x10, Value +0x14, pChangeFunction +0x18, pRefreshFunction +0x20 (member pointers: delta +0, index +2, pfn
// +4), ToolTip +0x28): label "Player n" (the game's own word of "Two Player"), value Cop / Racer, change / refresh
// RaceSetupBaseClass::MaybeChangeOpponentGrid / RefreshOpponentGrid (hooked already by race_choices.cpp, which hands our
// rows here: Be A Cop's screen has no opponents' row), the value's int here (kValues: kRoleValue | player << 4 | racer).
// The game's code shows, scrolls, highlights and animates them as its own. One cop at least: the last cop's step to
// Racer is refused (no sound, as the game's rows that cannot change).
// The roles are kept in the reserve (save states carry them); unset (not chosen since the start): NFS_COPS=1,3 (a test),
// else player 1 the cop and the others racers (the game's two-player Be A Cop). The race: cops4.cpp (custom()).
// Original: none of this (the hooks' handlers return at once).

#include "becop_roles.hpp"
#include "lan_setup.hpp"
#include "ghost.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <vector>

namespace native::becop_roles {

namespace {

// the reserve after players_menu's words (kPlayerWords + 0x40): the values, the parked screens, our words
constexpr std::uint32_t kBlock = native::players::kPlayerWords + 0x40u;
constexpr std::uint32_t kValues = kBlock, kParked = kBlock + 0x10u, kWordsAt = kBlock + 0x40u;
constexpr std::uint32_t kLabelWords = kWordsAt, kCopWord = kWordsAt + 0x80u, kRacerWord = kWordsAt + 0xA0u, kTipWords = kWordsAt + 0xC0u;
constexpr std::uint32_t kRacersWord = kTipWords + 0x100u, kRacersTipWords = kRacersWord + 0x20u;
constexpr std::uint32_t kSplashCopsWords = kRacersTipWords + 0x60u, kSplashSpeedersWords = kSplashCopsWords + 0x40u, kBlockEnd = kSplashSpeedersWords + 0x40u;
constexpr std::uint32_t kRacers = kBlock + 0x18u;    // the AI racers row's value: kRacersValue | count (0: not chosen yet)
constexpr std::uint32_t kRacersValue = 0x52430000u;  // "RC"
static_assert(kBlockEnd <= native::modern_memory::kEditorMarkers);
constexpr std::uint32_t kRoleValue = 0x434F5000u;  // "COP" | player << 4 | 1 for a racer (0: not chosen yet)
// our language ids (0x7F0D01xx the new cars', 0x7F0F0003 / 4 players_menu's)
constexpr std::uint32_t kLabelText = 0x7F0F0011u, kCopText = 0x7F0F0021u, kRacerText = 0x7F0F0022u, kTipText = 0x7F0F0023u;
constexpr std::uint32_t kRacersText = 0x7F0F0024u, kRacersTipText = 0x7F0F0025u;
constexpr std::uint32_t kSplashCopsText = 0x7F0F0026u, kSplashSpeedersText = 0x7F0F0027u;  // the splash's two headings
constexpr std::uint32_t kGameCopHeading = 0x2722Cu, kGameSpeederHeading = 0x2722Du;        // "Player 1: The Cop", "Player 2: The Speeder"
constexpr std::uint32_t kTwoPlayerText = 20004u;  // "Two Player"
// FrontendDatabase (Fred): GameType +0x1072C (7: FRED_CHALLENGE_GAME_BE_A_COP), NumPlayerCars +0x10734
constexpr std::uint32_t kGameType = game::Fred + 0x1072Cu, kNumPlayerCars = game::Fred + 0x10734u, kGameBeACop = 7u;
constexpr std::uint32_t kItemSize = 0x2Cu;
constexpr int kPlayers = 4;

bool g_reentry = false;

bool on() { return native::modern_mode::on() && native::players::moved(); }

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

std::string guest_string(std::uint32_t at, std::uint32_t max = 0x80u) {
    std::string s;
    for (std::uint32_t i = 0; at && i < max; ++i) {
        const char ch = static_cast<char>(ps2::ld8(at + i));
        if (!ch) break;
        s += ch;
    }
    return s;
}
void put(std::uint32_t at, const std::string &s, std::uint32_t room) {
    const std::size_t n = s.size() < room ? s.size() : room - 1u;
    for (std::size_t i = 0; i <= n; ++i) ps2::st8(at + static_cast<std::uint32_t>(i), i < n ? static_cast<std::uint8_t>(s[i]) : 0u);
}
bool all_upper(const std::string &s) {
    bool letters = false;
    for (const char ch : s) {
        if (std::islower(static_cast<unsigned char>(ch))) return false;
        letters = letters || std::isupper(static_cast<unsigned char>(ch));
    }
    return letters;
}
std::string upper(std::string s) {
    for (char &ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return s;
}

// NFS_COPS=1,3: the cop players' numbers (0: not set)
int env_cops() {
    static const int v = [] {
        const char *e = std::getenv("NFS_COPS");
        int mask = 0;
        for (const char *p = e; p && *p; ++p)
            if (*p >= '1' && *p <= '4') mask |= 1 << (*p - '1');
        return e && *e && !mask ? 1 : mask;
    }();
    return v;
}

std::uint32_t value_at(int n) { return kValues + 4u * static_cast<std::uint32_t>(n); }
bool chosen(int n) { return (ps2::ld32(value_at(n)) & ~0xFFu) == kRoleValue; }
void set_role(int n, bool cop) { ps2::st32(value_at(n), kRoleValue | static_cast<std::uint32_t>(n) << 4 | (cop ? 0u : 1u)); }

// the AI racers (the lead, 2026-12-18): every player a cop - 2 cops 5, 3 cops 7, 4 cops 8 at least ("for every new cop 2
// more racers"); other roles none at least (the game's two-player Be A Cop); at most 16 cars
int min_racers() {
    const int players = humans();
    if (!all_cops()) return 0;
    return players == 2 ? 5 : players == 3 ? 7 : 8;
}
int max_racers() { return 16 - humans(); }
int racers() {
    const std::uint32_t v = ps2::ld32(kRacers);
    int n = (v & ~0xFFu) == kRacersValue ? static_cast<int>(v & 0xFFu) : min_racers();
    if (n < min_racers()) n = min_racers();
    if (n > max_racers()) n = max_racers();
    return n;
}
void set_racers(int n) { ps2::st32(kRacers, kRacersValue | static_cast<std::uint32_t>(n)); }
// the racers row's value shown (FlailerPrintf "%d", as the game's opponent counts: RefreshNumOpponents)
void show_racers(ps2::Cpu &c, std::uint32_t screen, std::uint32_t object, int n) {
    call(c, game::FlailerSetLanguageID, {screen, object, 0u});
    call(c, game::FlailerPrintf, {screen, object, game::SelectTrack_LapsFormat, static_cast<std::uint32_t>(n)});
}

// "Be The Cop Setup" (BeACopChallengeSetup's options item's target, BeTheCopSetup's BuildMenu name)
bool be_the_cop_setup(std::uint32_t name) { return guest_string(name, 32) == "Be The Cop Setup"; }

// our words, once, in the case of the screen's own rows (`label`: the game's text of its first row)
void make_words(ps2::Cpu &c, std::uint32_t label) {
    if (ps2::ld8(kCopWord) != 0) return;
    const bool caps = all_upper(guest_string(call(c, game::GetTranslatedString, {label})));
    std::string two = guest_string(call(c, game::GetTranslatedString, {kTwoPlayerText}));  // "Two Player": its last word
    std::string word = two.substr(two.find_last_of(' ') == std::string::npos ? 0 : two.find_last_of(' ') + 1);
    if (word.size() > 1 && (word.back() == 's' || word.back() == 'S')) word.pop_back();  // ("Two Players": Player)
    if (word.empty()) word = "Player";
    for (int n = 0; n < kPlayers; ++n) {
        std::string s = word + " " + static_cast<char>('1' + n);
        put(kLabelWords + 0x20u * static_cast<std::uint32_t>(n), caps ? upper(s) : s, 0x20u);
    }
    put(kCopWord, caps ? "COP" : "Cop", 0x20u);
    put(kRacerWord, caps ? "RACER" : "Racer", 0x20u);
    const std::string tip = "Play this player as a cop or a racer.";
    put(kTipWords, tip, 0x100u);
    put(kRacersWord, caps ? "AI RACERS" : "AI Racers", 0x20u);
    put(kRacersTipWords, "The AI racers the cops chase.", 0x60u);
    std::fprintf(stderr, "[becop] the options' words: \"%s\" .. \"%s\", \"%s\" / \"%s\"\n", guest_string(kLabelWords).c_str(),
                 guest_string(kLabelWords + 0x60u).c_str(), guest_string(kCopWord).c_str(), guest_string(kRacerWord).c_str());
}

// void RaceSetupBaseClass::BuildMenu(RaceSetupBaseClass *, char *screen_name): Be The Cop Setup with 2+ players: our rows
// appended to its Changeables (+4: the list's head; after the game's three), then the game's BuildMenu
bool build_menu(ps2::Cpu &c) {
    native::ghost::build_menu(c);  // (the Ghost Car row on "Free Run Setup", ghost.cpp)
    native::lan_setup::build_menu(c);  // (LAN play: the host's rows on "Single Race Setup", lan_setup.cpp)
    if (g_reentry || !on() || ps2::ld32(kGameType) != kGameBeACop) return false;
    const std::uint32_t self = c.r[4].w[0], head = self + 4u;
    const int players = humans();
    if (players < 2 || !be_the_cop_setup(c.r[5].w[0])) return false;
    const std::uint32_t first = ps2::ld32(head);
    if (!first || first == head) return false;  // (no row of the game's to take the member pointers' form from)
    make_words(c, ps2::ld32(first + 0x10u));
    for (int n = 0; n < kPlayers; ++n)
        if (!chosen(n)) set_role(n, is_cop(n));
    int count = 0;
    for (std::uint32_t at = ps2::ld32(head); at && at != head && count < 16; at = ps2::ld32(at)) ++count;
    set_racers(racers());
    for (int n = 0; n <= players && count < 8; ++n, ++count) {  // (n == players: the AI racers' row)
        const std::uint32_t item = call(c, game::bMalloc, {kItemSize, 0u, 0u, 0x10u});
        if (!item) break;
        for (std::uint32_t i = 0; i < kItemSize; i += 4) ps2::st32(item + i, 0);
        ps2::st32(item + 0x10u, n < players ? kLabelText + static_cast<std::uint32_t>(n) : kRacersText);
        ps2::st32(item + 0x14u, n < players ? value_at(n) : kRacers);
        for (std::uint32_t i = 0; i < 0x10u; i += 4) ps2::st32(item + 0x18u + i, ps2::ld32(first + 0x18u + i));  // the game's form
        ps2::st32(item + 0x1Cu, game::RaceSetupBaseClass_MaybeChangeOpponentGrid);
        ps2::st32(item + 0x24u, game::RaceSetupBaseClass_RefreshOpponentGrid);
        ps2::st32(item + 0x28u, n < players ? kTipText : kRacersTipText);
        const std::uint32_t last = ps2::ld32(head + 4u);  // at the list's end (bList: HeadNode Next +0, Prev +4)
        ps2::st32(last, item), ps2::st32(head + 4u, item);
        ps2::st32(item, head), ps2::st32(item + 4u, last);
    }
    std::fprintf(stderr, "[becop] Be The Cop Setup: %d players' rows:", players);
    for (int n = 0; n < players; ++n) std::fprintf(stderr, " %d %s", n + 1, is_cop(n) ? "cop" : "racer");
    std::fprintf(stderr, ", %d AI racers\n", racers());
    return false;  // the game's BuildMenu
}

}  // namespace

int humans() {
    const int wanted = native::players::wanted_players();
    if (wanted >= 3) return wanted;
    return ps2::ld32(kNumPlayerCars) == 2 ? 2 : 1;
}

bool is_cop(int n) {
    if (n < 0 || n >= kPlayers) return false;
    if (on() && chosen(n)) return (ps2::ld32(value_at(n)) & 1u) == 0;
    if (const int mask = env_cops()) return (mask >> n) & 1;
    return n == 0;
}

bool all_cops() {
    const int players = humans();
    if (players < 2) return false;
    for (int n = 0; n < players; ++n)
        if (!is_cop(n)) return false;
    return true;
}

// RaceParameters (both builds): TimeTrialTime +0x24 (Timer: seconds x 4000), NumAICars +0x34, PlayerStartPosition[2]
// +0x3C, BeACop +0x274, BeACopResetTimerAfterArrest +0x278, nNumTicketsBeforeArrest +0x27C; Fred ChallengeScreenData
// +8 (mSkillLevel +0xC)
// The game's Be A Cop (SetupRaceParametersAfterRaceSetup): one player 4 AI racers (min(4, 8 - players)), no ticket
// before the arrest, the timer reset after each arrest, the time by the skill level (0: 150 s, 1: 125, 2: 110); two
// players none, 2 tickets, no reset, 300 s (the racer's). All cops (2-4): the AI racers below, the one player's rules
// (cops4.cpp runs BeACopThink as the one-player game's while no human racer). Players 3 / 4 take AI racers' places
// (players.cpp player_driver): the AI count holds them too; players 1 / 2 start after them (as the game places them).
void all_cops_race() {
    if (!on() || ps2::ld32(kGameType) != kGameBeACop || ps2::ld32(kNumPlayerCars) != 2) return;
    constexpr std::uint32_t kRace = game::TheRaceParameters;
    const int players = humans(), racers = native::becop_roles::racers();
    if (racers <= 0) return;  // (the game's two-player Be A Cop: none)
    const std::uint32_t ai = static_cast<std::uint32_t>(racers + players - 2);
    ps2::st32(kRace + 0x34u, ai);
    ps2::st8(kRace + 0x3Cu, static_cast<std::uint8_t>(ai + 1u));
    ps2::st8(kRace + 0x3Du, static_cast<std::uint8_t>(ai + 2u));
    if (ps2::ld32(game::MaximumNumAICars) < ai) ps2::st32(game::MaximumNumAICars, ai);
    if (!all_cops()) {  // (a human racer too: the two-player rules)
        std::fprintf(stderr, "[becop] %d players: %d AI racers too (%u AI drivers)\n", players, racers, ai);
        return;
    }
    const std::uint32_t skill = ps2::ld32(game::Fred + 8u + 0xCu);
    const std::uint32_t seconds = skill == 1u ? 125u : skill == 2u ? 110u : 150u;
    ps2::st32(kRace + 0x24u, static_cast<std::uint32_t>(static_cast<float>(seconds) * 4000.0f + 0.5f));
    ps2::st32(kRace + 0x278u, 1u);
    ps2::st32(kRace + 0x27Cu, 0u);
    std::fprintf(stderr, "[becop] all %d players cops: %d AI racers to chase (%u AI drivers), %u s, the one-player rules\n", players, racers, ai,
                 seconds);
}

bool custom() {
    const int players = humans();
    if (players >= 3) return true;
    return players == 2 && !(is_cop(0) && !is_cop(1));
}

// bool RaceSetupBaseClass::MaybeChangeOpponentGrid(RaceSetupBaseClass *, int direction, int *value): one of our rows
// the racers row's value object (its ChangeText) on screen `self`'s list (0: none)
std::uint32_t racers_object(std::uint32_t self) {
    const std::uint32_t head = self + 4u;
    int guard = 0;
    for (std::uint32_t at = ps2::ld32(head); at && at != head && guard < 16; at = ps2::ld32(at), ++guard)
        if (ps2::ld32(at + 0x14u) == kRacers) return ps2::ld32(at + 0xCu);
    return 0;
}
bool change(ps2::Cpu &c) {
    const std::uint32_t value = c.r[6].w[0];
    if (on() && value == kRacers) {  // the AI racers: min_racers() .. 16 - players (wrapping)
        const int dir = static_cast<std::int32_t>(c.r[5].w[0]) < 0 ? -1 : 1, lo = min_racers(), hi = max_racers();
        int n = racers() + dir;
        if (n < lo) n = hi;
        if (n > hi) n = lo;
        const bool changed = n != racers();
        set_racers(n);
        c.r[2].sd[0] = changed ? 1 : 0;
        return true;
    }
    if (!on() || value < kValues || value >= kValues + 4u * kPlayers) return false;
    const int n = static_cast<int>((value - kValues) / 4u), players = humans();
    const bool cop = !is_cop(n);
    int cops = cop ? 1 : 0;
    for (int k = 0; k < players; ++k)
        if (k != n && is_cop(k)) ++cops;
    if (cops == 0) {  // (the last cop stays one)
        c.r[2].sd[0] = 0;
        return true;
    }
    set_role(n, cop);
    std::fprintf(stderr, "[becop] player %d: %s\n", n + 1, cop ? "a cop" : "a racer");
    // the AI racers follow the roles (every player a cop: their minimum); the row shown again
    const int was = static_cast<int>(ps2::ld32(kRacers) & 0xFFu);
    set_racers(racers());
    if (racers() != was)
        if (const std::uint32_t object = racers_object(c.r[4].w[0])) show_racers(c, ps2::ld32(c.r[4].w[0]), object, racers());
    c.r[2].sd[0] = 1;
    return true;
}

// void RaceSetupBaseClass::RefreshOpponentGrid(RaceSetupBaseClass *, int value, int changeable_item): Cop / Racer
bool refresh(ps2::Cpu &c) {
    const std::uint32_t value = c.r[5].w[0];
    if (on() && (value & ~0xFFu) == kRacersValue) {
        show_racers(c, ps2::ld32(c.r[4].w[0]), c.r[6].w[0], static_cast<int>(value & 0xFFu));
        return true;
    }
    if (!on() || (value & ~0xFFu) != kRoleValue) return false;
    call(c, game::FlailerSetLanguageID, {ps2::ld32(c.r[4].w[0]), c.r[6].w[0], (value & 1u) ? kRacerText : kCopText});
    return true;
}

std::uint32_t text(ps2::Cpu &, std::uint32_t id) {
    if (id >= kLabelText && id < kLabelText + kPlayers) return ps2::ld8(kCopWord) ? kLabelWords + 0x20u * (id - kLabelText) : 0u;
    if (id == kCopText) return ps2::ld8(kCopWord) ? kCopWord : 0u;
    if (id == kRacerText) return ps2::ld8(kRacerWord) ? kRacerWord : 0u;
    if (id == kTipText) return ps2::ld8(kTipWords) ? kTipWords : 0u;
    if (id == kRacersText) return ps2::ld8(kRacersWord) ? kRacersWord : 0u;
    if (id == kRacersTipText) return ps2::ld8(kRacersTipWords) ? kRacersTipWords : 0u;
    if (id == kSplashCopsText) return ps2::ld8(kSplashCopsWords) ? kSplashCopsWords : 0u;
    if (id == kSplashSpeedersText) return ps2::ld8(kSplashSpeedersWords) ? kSplashSpeedersWords : 0u;
    return 0;
}

std::uint32_t parked_screen(int k) { return k >= 0 && k < 2 && on() ? ps2::ld32(kParked + 4u * static_cast<std::uint32_t>(k)) : 0u; }
void park_screen(int k, std::uint32_t screen) {
    if (k >= 0 && k < 2 && on()) ps2::st32(kParked + 4u * static_cast<std::uint32_t>(k), screen);
}

// void PreRace2PBeACop::HandleEvent(PreRace2PBeACop *, ScreenMessage, ScreenCallbackData *): the Be A Cop splash
// ("Pre Race 2P Be A Cop": "Player 1: The Cop" over the cop's objective, "Player 2: The Speeder" over the speeder's) with
// the players' real roles (the lead 2026-12-19: "real roles"): the cops' heading over the cop's objective, the racers'
// over the speeder's, made from the game's own two headings ("Players 2 & 3: The Cops", "AI Racers: The Speeders" when
// every player is a cop). The headings are unnamed text objects (one hash): found by their text ids. The game's own
// roles (two players, player 1 the cop): the game's splash. NFS_BECOP_SPLASH_LOG=1 lists the screen's objects once.
namespace {
// "Player 1: The Cop" -> the words before the number ("Player"), after it (": The Cop")
void split_heading(const std::string &s, std::string &word, std::string &tail) {
    const std::size_t d = s.find_first_of("1234");
    word = d == std::string::npos ? "Player" : s.substr(0, d);
    while (!word.empty() && word.back() == ' ') word.pop_back();
    tail = d == std::string::npos ? s : s.substr(d + 1);
}
std::string plural(const std::string &w) { return w.empty() ? w : w + (std::isupper(static_cast<unsigned char>(w.back())) ? "S" : "s"); }
std::string heading(const std::string &word, const std::string &tail, const std::vector<int> &who) {
    if (who.size() == 1) return word + " " + std::to_string(who[0] + 1) + tail;
    std::string list;
    for (std::size_t i = 0; i < who.size(); ++i) list += (i ? i + 1 == who.size() ? " & " : ", " : "") + std::to_string(who[i] + 1);
    return plural(word) + " " + list + plural(tail);
}
}  // namespace

bool splash_event(ps2::Cpu &c) {
    constexpr std::uint32_t kScreenRender = 19u;  // ScreenMessage SCREEN_RENDER
    if (g_reentry || c.r[5].w[0] != kScreenRender || !c.r[4].w[0]) return false;
    const std::uint32_t screen_hash = ps2::ld32(c.r[4].w[0]);
    const std::uint32_t scr = call(c, game::FindFlailerScreen, {screen_hash});
    const std::uint32_t list = scr ? scr + 0x20u : 0u;  // FlailerScreenChunk: its objects' list (+0x20)
    static const bool log = [] { const char *v = std::getenv("NFS_BECOP_SPLASH_LOG"); return v && *v == '1'; }();
    static bool listed = false;
    if (log && !listed && list) {
        listed = true;
        int n = 0;
        for (std::uint32_t o = ps2::ld32(list); o && o != list && n < 200; o = ps2::ld32(o), ++n) {
            const std::uint32_t lang = ps2::ld32(o + 0x60u);
            const std::uint32_t t = lang ? call(c, game::GetTranslatedString, {lang}) : 0u;
            std::fprintf(stderr, "[becop] splash object %08X \"%s\" visible %u language %08X \"%s\"\n", ps2::ld32(o + 0x08u), guest_string(o + 0x10u, 24).c_str(),
                         ps2::ld8(o + 0x29u), lang, t ? guest_string(t, 60).c_str() : "");
        }
    }
    if (!list) return false;
    if (!on() || !custom()) {  // the game's roles: the game's headings (back, if an earlier race set ours on this screen)
        int k = 0;
        for (std::uint32_t o = ps2::ld32(list); o && o != list && k < 200; o = ps2::ld32(o), ++k) {
            const std::uint32_t lang = ps2::ld32(o + 0x60u);
            if (lang == kSplashCopsText) call(c, game::FlailerTextChunk_SetLanguageID, {o, kGameCopHeading});
            if (lang == kSplashSpeedersText) call(c, game::FlailerTextChunk_SetLanguageID, {o, kGameSpeederHeading});
        }
        return false;
    }
    // our two headings (made again each time: the roles may change between races)
    std::vector<int> cops, racers;
    for (int n = 0; n < humans(); ++n) (is_cop(n) ? cops : racers).push_back(n);
    std::string word, cop_tail, speeder_tail, w2;
    split_heading(guest_string(call(c, game::GetTranslatedString, {kGameCopHeading})), word, cop_tail);
    split_heading(guest_string(call(c, game::GetTranslatedString, {kGameSpeederHeading})), w2, speeder_tail);
    put(kSplashCopsWords, heading(word, cop_tail, cops), 0x40u);
    const bool caps = all_upper(word);
    put(kSplashSpeedersWords, racers.empty() ? (caps ? "AI RACERS" : "AI Racers") + plural(speeder_tail) : heading(word, speeder_tail, racers), 0x40u);
    int n = 0;
    for (std::uint32_t o = ps2::ld32(list); o && o != list && n < 200; o = ps2::ld32(o), ++n) {
        const std::uint32_t lang = ps2::ld32(o + 0x60u);
        const std::uint32_t want = lang == kGameCopHeading ? kSplashCopsText : lang == kGameSpeederHeading ? kSplashSpeedersText : 0u;
        if (want) call(c, game::FlailerTextChunk_SetLanguageID, {o, want});
    }
    static bool told = false;
    if (!told) {
        told = true;
        std::fprintf(stderr, "[becop] splash: \"%s\" / \"%s\"\n", guest_string(kSplashCopsWords).c_str(), guest_string(kSplashSpeedersWords).c_str());
    }
    return false;  // the game draws the screen, its two objectives (the cop's, the speeder's) under our headings
}

}  // namespace native::becop_roles

NFS_NATIVE(game::PreRace2PBeACop_HandleEvent_hook, "PreRace2PBeACop::HandleEvent", native::becop_roles::splash_event);
NFS_NATIVE(game::RaceSetupBaseClass_BuildMenu_hook, "RaceSetupBaseClass::BuildMenu", native::becop_roles::build_menu);
