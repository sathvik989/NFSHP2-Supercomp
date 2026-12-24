// H64: Modern mode's full grid from the front end. The single race's setup has an "opponents" choice (DataSingleRaceSetup
// mOpponentGrid without cops, mOpponentGridCops with them: 0 none, 1 one, 2 the full grid), turned into
// TheRaceParameters.NumAICars by FrontendDatabase::SetupRaceParametersAfterRaceSetup (0x00184640): with one player the
// full grid is 7 AI without cops and 3 with them (one opponent 1, none 0), and the player starts last
// (PlayerStartPosition[0] = NumAICars + 1). FrontendDatabase::StartRace then caps NumAICars by MaximumNumAICars (7 in the
// executable) and players + AI by 8 (the raised limits' toggles make that 16).
// With the raised limits on (Modern mode, 128 MB: modern_memory::limits_on), a single race with one player and the full
// grid picked gets 15 AI (16 racers), the player still last; MaximumNumAICars is 15 for that race and the game's own value
// again for any other choice. Cops and traffic stay as the menu says. Two players, the knockouts and the events: the
// game's own numbers. NFS_FULL_GRID=0: off. Original: the game's code (the hook returns at once).

#include "becop_roles.hpp"
#include "game/game.hpp"
#include "lan_menu.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace native::race_choices {
std::int32_t chosen_opponents();  // race_choices.cpp (H72)
}

namespace native::full_grid {

namespace {

constexpr std::uint32_t kSetup = game::FrontendDatabase_SetupRaceParametersAfterRaceSetup, kFred = game::Fred;
constexpr std::uint32_t kMaxAI = game::MaximumNumAICars, kRace = game::TheRaceParameters;
// FrontendDatabase GameType +0x1072C (FRED_CHALLENGE_GAME_SINGLE_RACE 3), NumPlayerCars +0x10734 (the same in both builds);
// RaceParameters NumAICars +0x34, PlayerStartPosition[0] +0x3C (signed char)
constexpr std::uint32_t kGameType = 0x1072Cu, kNumPlayerCars = 0x10734u, kSingleRace = 3;
constexpr std::int32_t kFullGridAI = 15;
bool g_reentry = false;
bool g_have_max = false;
std::uint32_t g_game_max = 0;  // MaximumNumAICars as the game set it (restored for any other choice)

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_FULL_GRID"); return !(e && *e == '0'); }();
    return v && native::modern_memory::limits_on();
}

// FrontendDatabase::SetupRaceParametersAfterRaceSetup(FrontendDatabase*): the game's, then the full grid made 15 AI
bool setup_after_race_setup(ps2::Cpu &c) {
    if (g_reentry) return false;
    // (LAN play's host, 2026-12-23) its race is set up as one player's - the setup screen's rows are one player's, lan_setup.cpp - also when this
    // device brings more players and Fred.NumPlayerCars is 2 for the car select (two players with cops: no AI racers at all): 1 for this call
    struct OnePlayer {
        std::uint32_t was = ps2::ld32(kFred + kNumPlayerCars);
        bool held = native::modern_mode::on() && native::lan_menu::hosting() && was == 2u;
        OnePlayer() { if (held) ps2::st32(kFred + kNumPlayerCars, 1u); }
        ~OnePlayer() { if (held) ps2::st32(kFred + kNumPlayerCars, was); }
    } one_player;
    if (!on() && !one_player.held) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry = true;
        ps2::call(c, kSetup, 32);
        g_reentry = false;
    }
    c.r[31] = ra;
    if (!on()) return true;
    if (!g_have_max) g_have_max = true, g_game_max = ps2::ld32(kMaxAI);
    const std::int32_t ai = static_cast<std::int32_t>(ps2::ld32(kRace + 0x34u));
    // the full grid: 7 AI without cops, 3 with them (the only choice above one opponent)
    const bool single = ps2::ld32(kFred + kGameType) == kSingleRace;
    // (H109, the lead 2026-11-18) a two-player single race (3 / 4 players run them) with opponents: the count chosen
    // (race_choices.cpp, 1 .. 16 - players), all players last: players 3 / 4 take the last AI places (players.cpp), so
    // the AI are the opponents plus one a player above two; players 1 / 2 after them (as the game places them)
    if (single && ps2::ld32(kFred + kNumPlayerCars) == 2 && ai > 0 && native::race_choices::chosen_opponents() > 0) {
        const std::int32_t players = std::max(2, native::players::wanted_players());
        const std::int32_t n = native::race_choices::chosen_opponents() + players - 2;
        ps2::st32(kRace + 0x34u, static_cast<std::uint32_t>(n));
        ps2::st8(kRace + 0x3Cu, static_cast<std::uint8_t>(n + 1));
        ps2::st8(kRace + 0x3Du, static_cast<std::uint8_t>(n + 2));
        ps2::st32(kMaxAI, static_cast<std::uint32_t>(std::max(n, static_cast<std::int32_t>(g_game_max))));
        std::fprintf(stderr, "[limits] %d players, opponents picked: %d AI -> %d (%d racers, the players last)\n", players, ai,
                     n - (players - 2), n + 2);
        return true;
    }
    const bool full = single && ps2::ld32(kFred + kNumPlayerCars) == 1 && ai >= 3;
    if (!full) {
        ps2::st32(kMaxAI, g_game_max);
        native::becop_roles::all_cops_race();  // (H109) Be A Cop, every player a cop: AI racers to chase
        return true;
    }
    // H72: the count chosen one by one (race_choices.cpp), else the full 15
    const std::int32_t chosen = native::race_choices::chosen_opponents(), n = chosen > 0 ? chosen : kFullGridAI;
    ps2::st32(kRace + 0x34u, static_cast<std::uint32_t>(n));
    ps2::st8(kRace + 0x3Cu, static_cast<std::uint8_t>(n + 1));
    ps2::st32(kMaxAI, static_cast<std::uint32_t>(n > static_cast<std::int32_t>(g_game_max) ? n : static_cast<std::int32_t>(g_game_max)));
    static int told = 0;
    if (told++ < 4) std::fprintf(stderr, "[limits] opponents picked: %d AI -> %d (%d racers, the player starts last)\n", ai, n, n + 1);
    return true;
}

}  // namespace

}  // namespace native::full_grid

NFS_NATIVE(game::FrontendDatabase_SetupRaceParametersAfterRaceSetup_hook, "FrontendDatabase::SetupRaceParametersAfterRaceSetup", native::full_grid::setup_after_race_setup);
