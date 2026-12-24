#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

// (H109 phase 7, the lead's design 2026-12-18) Be A Cop with 2-4 players: each player a cop or a racer, chosen in the race
// options (the game's "Be The Cop Setup": rows "Player n: Cop / Racer"); becop_roles.cpp
namespace native::becop_roles {

// the front end's players for the next race: 3 / 4 (players_menu), else the game's Fred.NumPlayerCars (1 / 2)
int humans();

// player n (0..3) a cop: NFS_COPS=1,3 (the cop players' numbers, a test) over the options' rows; by default player 1 the
// cop, the others racers (the game's two-player Be A Cop)
bool is_cop(int n);

// the roles are not the game's own (player 1 the only cop of two): our cops (cops4.cpp) run the race; always with 3 / 4
bool custom();

// every player a cop (2-4 players): the race gets AI racers to chase (all_cops_race, after the game's race setup)
bool all_cops();

// (full_grid.cpp, FrontendDatabase::SetupRaceParametersAfterRaceSetup after the game's) the lead's choice 2026-12-18 ("for
// every new cop we add 2 more racers"): 2 cops 5 AI racers, 3 cops 7, 4 cops 8, under the one-player Be A Cop's rules
void all_cops_race();

// (race_choices.cpp's hooks) RaceSetupBaseClass::MaybeChangeOpponentGrid / RefreshOpponentGrid on one of our rows (true:
// handled)
bool change(ps2::Cpu &c);
bool refresh(ps2::Cpu &c);

// GetTranslatedString: our words (the rows' "Player n", "Cop", "Racer", their help), 0 for any other id
std::uint32_t text(ps2::Cpu &c, std::uint32_t id);

// the game's car select's FlailerScreens of players 3 / 4 put away from the 4-way screen's node (frontend4.cpp): kept here
// (guest memory: save states carry them), [k] for player 3 + k
std::uint32_t parked_screen(int k);
void park_screen(int k, std::uint32_t screen);

}  // namespace native::becop_roles
