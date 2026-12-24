// H72: Modern mode's single race choices: opponents one by one (1..15) and laps one by one (2..10).
//
// Opponents. RaceSetupBaseClass::MaybeChangeOpponentGrid (0x001B4AF0) toggles the single race's "opponents" value
// (DataSingleRaceSetup mOpponentGrid / mOpponentGridCops: 0 none, 1 one, 2 the full grid; with one player 1 <-> 2) and
// RefreshOpponentGrid (0x001B4B78) shows it through OpponentGridLanguageIDs[value] (three entries, no bounds check).
// The value lives in Fred, which is the memory card's savegame as a whole: a 9 saved there would leave Original mode on
// that card with the option stuck, a text read past the table and 0 AI (FrontendDatabase::SetupRaceParametersAfterRace-
// Setup maps 0 / 1 / 2 only). So Fred keeps the game's own values (1 for one opponent, 2 for more) and the count itself
// is ours (g_opponents): left / right step it through 1..15 (wrapping), the text is the game's own number line
// (RefreshNumOpponents: FlailerSetLanguageID(.., 0) then FlailerPrintf "%d"), and full_grid.cpp gives the race that
// many AI when Fred says 2. Only with the raised limits (Modern + 128 MB). Two players (and 3 / 4: their races are two-
// player ones) step none, 1 .. 8 - players (Fred 0 / 2; the lead 2026-12-22: 6 / 5 / 4 for 2 / 3 / 4 players).
//
// Laps. SelectTrackScreen::HandleLapSelection (0x0019DE70) halves (PAD_LEFT, below 2 -> 8) or doubles (PAD_RIGHT, above 8
// -> 2) Data.mNumLaps (+0x8), prints it with FlailerPrintf(ScreenHash +0x14, 0x7E544804, "%d", laps) and moves the
// highlight; StartRace copies it into TheRaceParameters.NumLapsInRace. In Modern the game's handler still runs (its
// sound, highlight), then the laps are set one step from where they were (2..10, wrapping) and printed again. The
// number is the game's own field, saved with Fred: Original shows and races any lap count, only its own left / right
// steps fall back onto 2 / 4 / 8.
// 9 laps (the H72 audit): the high score tables have lap slots for 1-8 and 10 laps (GetUniqueLapIndex's {1,..,8,10}); a
// 9-lap race's total time would be filed in the 1-lap slot and overwrite those records, which go to the memory card
// (FrontendDatabase.ChallengeHighScores). HighScoreTable::MaybeRecordHighScore (0x00184E60) records nothing for a
// 9-lap race in Original (it never makes one itself; it only meets one on a card a Modern run saved); Modern: records.cpp.
// NFS_RACE_CHOICES=0: off. Original: the game's code (the hooks return at once), but for the 9-lap guard.

#include "becop_roles.hpp"
#include "lan_menu.hpp"
#include "lan_setup.hpp"
#include "ghost.hpp"
#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "players.hpp"
#include "records.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace native::race_choices {

namespace {

constexpr std::uint32_t kRefreshNumOpponents = game::RaceSetupBaseClass_RefreshNumOpponents;
constexpr std::uint32_t kHandleLapSelection = game::SelectTrackScreen_HandleLapSelection_hook, kFlailerPrintf = game::FlailerPrintf;
constexpr std::uint32_t kLapsFormat = game::SelectTrack_LapsFormat;  // "%d"
constexpr std::uint32_t kFred = game::Fred, kNumPlayerCars = 0x10734u, kRace = game::TheRaceParameters;
constexpr std::uint32_t kLapsItem = 0x7E544804u;      // the lap count's text item
constexpr std::uint32_t kPadLeft = 6, kPadRight = 7;  // ScreenMessage MENUITEM_PAD_LEFT / _RIGHT
constexpr std::int32_t kMaxOpponents = 15, kMinLaps = 2, kMaxLaps = 10;

std::int32_t g_opponents = 0;  // the single race's opponents (1..15) while Fred's value is 2; 0: not chosen yet
bool g_reentry_laps = false;

bool switch_on() {
    static const bool v = [] { const char *e = std::getenv("NFS_RACE_CHOICES"); return !(e && *e == '0'); }();
    return v;
}
// (the lead, 2026-11-18) with two players too (the front end's two-player races: 3 / 4 players run them), where the game's
// choice is none (0) or the full grid (2: min(chosen, 8 - players) AI, the players last): ours none, 1 .. 8 - players
bool opponents_on() {
    const std::uint32_t players = ps2::ld32(kFred + kNumPlayerCars);
    return switch_on() && native::modern_memory::limits_on() && (players == 1 || players == 2);
}
bool one_player() { return ps2::ld32(kFred + kNumPlayerCars) == 1; }
// (the lead, 2026-12-22: "we will limit the no of opponents to 4 for 4 player, 5 for 3 and 6 for 2") 8 cars at most with 2-4 players
std::int32_t max_opponents() { return one_player() ? kMaxOpponents : 8 - std::max(2, native::players::wanted_players()); }

// RaceSetupBaseClass::MaybeChangeOpponentGrid(RaceSetupBaseClass*, int direction, int *value)
bool maybe_change_opponent_grid(ps2::Cpu &c) {
    if (native::ghost::change(c)) return true;  // (the Ghost Car row, ghost.cpp)
    if (native::lan_setup::change(c)) return true;  // (LAN play: the host's rows, lan_setup.cpp)
    if (native::becop_roles::change(c)) return true;  // (H109: Be A Cop's Player n: Cop / Racer rows, becop_roles.cpp)
    if (!opponents_on()) return false;
    const std::int32_t dir = static_cast<std::int32_t>(c.r[5].w[0]);
    const std::uint32_t value = c.r[6].w[0];
    // (LAN play's host, the lead 2026-12-21: "none" too - the players alone; the game's own value 0, as its two-player setup has it)
    const bool lan = one_player() && native::lan_menu::hosting();
    const std::int32_t top = max_opponents(), bottom = one_player() && !lan ? 1 : 0;
    std::int32_t n = ps2::ld32(value) == 2 ? (g_opponents > 1 || (!one_player() && g_opponents > 0) ? std::min(g_opponents, top) : top) : lan ? static_cast<std::int32_t>(ps2::ld32(value)) : bottom;
    // (LAN play's host, the lead 2026-12-23: none, 1, 2, 3 or Max - "16 slots in a race, if x players join then opponents will be 16 - x";
    // Max is the full grid here (kMaxOpponents), counted when the race is made: lan_menu.cpp make_race)
    if (lan) n = n > 3 ? (dir < 0 ? 4 : kMaxOpponents) : n == 0 && dir < 0 ? kMaxOpponents + 1 : n == 3 && dir >= 0 ? kMaxOpponents - 1 : n;
    n += dir < 0 ? -1 : 1;
    if (n < bottom) n = top;
    if (n > top) n = bottom;
    g_opponents = n;
    // Fred: the game's own values only (one player: 1 one, 2 more; two players: 0 none, 2 some)
    ps2::st32(value, lan ? (n > 1 ? 2u : static_cast<std::uint32_t>(n)) : one_player() ? (n > 1 ? 2u : 1u) : (n > 0 ? 2u : 0u));
    // "changed" (the lead, 2026-11-18: the count stopped animating): the caller plays the item's change animation on it
    c.r[2].sd[0] = 1;
    return true;
}

// RaceSetupBaseClass::RefreshOpponentGrid(RaceSetupBaseClass*, int value, int item): the count as a number
bool refresh_opponent_grid(ps2::Cpu &c) {
    if (native::ghost::refresh(c)) return true;
    if (native::lan_setup::refresh(c)) return true;
    if (native::becop_roles::refresh(c)) return true;  // (H109: Be A Cop's rows)
    if (!opponents_on()) return false;
    const std::uint32_t value = c.r[5].w[0];
    if (value == 1 && one_player()) g_opponents = 1;
    else if (value == 2 && g_opponents < (one_player() ? 2 : 1)) g_opponents = max_opponents();  // the full grid as the game left it
    else if (value != 2) return false;                                                       // (two players' none: the game's)
    g_opponents = std::min(g_opponents, max_opponents());
    if (one_player() && native::lan_menu::hosting() && g_opponents > 3) {  // (LAN play's host: more than 3 is Max)
        g_opponents = kMaxOpponents;
        return native::lan_setup::refresh_max(c);
    }
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        c.r[5].sd[0] = g_opponents;  // (this, count, item): the game's number line
        ps2::call(c, kRefreshNumOpponents, 32);
    }
    c.r[31] = ra;
    return true;
}

// SelectTrackScreen::HandleLapSelection(SelectTrackScreen*, ScreenMessage, ScreenCallbackData*)
bool handle_lap_selection(ps2::Cpu &c) {
    if (g_reentry_laps || !switch_on() || !native::modern_mode::on()) return false;
    const std::uint32_t msg = c.r[5].w[0];
    if (msg != kPadLeft && msg != kPadRight) return false;
    const std::uint32_t self = c.r[4].w[0];
    std::int32_t laps = static_cast<std::int32_t>(ps2::ld32(self + 0x8u)) + (msg == kPadRight ? 1 : -1);
    if (laps < kMinLaps) laps = kMaxLaps;
    if (laps > kMaxLaps) laps = kMinLaps;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_laps = true;
        ps2::call(c, kHandleLapSelection, 32);  // the game's: its sound, highlight, its own 2 / 4 / 8 step
        g_reentry_laps = false;
        ps2::st32(self + 0x8u, static_cast<std::uint32_t>(laps));
        c.r[4].sd[0] = static_cast<std::int32_t>(ps2::ld32(self + 0x14u));  // ScreenHash
        c.r[5].sd[0] = static_cast<std::int32_t>(kLapsItem);
        c.r[6].sd[0] = static_cast<std::int32_t>(kLapsFormat);
        c.r[7].sd[0] = laps;
        ps2::call(c, kFlailerPrintf, 32);
    }
    c.r[31] = ra;
    return true;
}

// HighScoreTable::MaybeRecordHighScore(HighScoreTable*, Race*, RacingCar*): 0 (nothing recorded) for a 9-lap race
bool maybe_record_high_score(ps2::Cpu &c) {
    if (native::records::on()) return native::records::record(c);  // (Modern: every car, track and lap count, into our own table: records.cpp)
    if (ps2::ld32(kRace + 0x2Cu) != 9) return false;  // NumLapsInRace: 9 has no slot
    static int told = 0;
    if (told++ < 2) std::fprintf(stderr, "[limits] a 9-lap race: no high score recorded\n");
    c.r[2].sd[0] = 0;
    return true;
}

}  // namespace

// full_grid.cpp: the AI count for a single race whose Fred value says "more than one" (0: the game's / H64's full grid)
std::int32_t chosen_opponents() { return opponents_on() && g_opponents > (one_player() ? 1 : 0) ? std::min(g_opponents, max_opponents()) : 0; }

}  // namespace native::race_choices

NFS_NATIVE(game::RaceSetupBaseClass_MaybeChangeOpponentGrid_hook, "RaceSetupBaseClass::MaybeChangeOpponentGrid", native::race_choices::maybe_change_opponent_grid);
NFS_NATIVE(game::RaceSetupBaseClass_RefreshOpponentGrid_hook, "RaceSetupBaseClass::RefreshOpponentGrid", native::race_choices::refresh_opponent_grid);
NFS_NATIVE(game::SelectTrackScreen_HandleLapSelection_hook, "SelectTrackScreen::HandleLapSelection", native::race_choices::handle_lap_selection);
NFS_NATIVE(game::HighScoreTable_MaybeRecordHighScore_hook, "HighScoreTable::MaybeRecordHighScore", native::race_choices::maybe_record_high_score);
