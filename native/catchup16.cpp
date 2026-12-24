// H66 (MODERN_MODE_PLAN, the raised limits): the AI's catch-up with more than 8 racers. Modern mode only.
//
// AICarController::DecideBoostFactor (0x00190760; release 0x001928F0) sets each AI car's BoostFactor from the race
// positions (RacingCar::RacePosition, +0x0A, 1-based) of the car and of the catch-up player, through two tables made
// for 8 racers (TheDifficultyInfo, 0x002E7980):
// - CalculateDistanceAndPositionBoost: AIPositionBoostLoSkill / HiSkill[16] (+0x70 / +0xB0) at (player - me) + 7
//   (+ 8 behind the player): 1..14 for 8 racers; with 16, -7..22: the reads run into AIDistanceBoostHiSkill before
//   and AIPositionRatioOverOne after (other numbers as boosts: the far AI pushed / held wrongly);
// - the speed-ratio table AIPositionRatioOverOne / UnderOne[8][2] (+0xF0 / +0x130) at the player's position - 1:
//   from 9th on it reads the next table / AISkillLevel.
// With the raised limits and more than 8 racers (one player): for the game's call, both cars' positions are put on the
// game's 8-place scale (place p of n -> (p - 1) * 8 / n + 1) and restored after, so every lookup stays inside its table
// and the boost follows the same curve over the whole field. Only when the race's catch-up is on (TheRaceParameters.Boost
// != 0 and CarControllerDisableCatchup 0: otherwise the game sets BoostFactor 1 without reading positions).
// Original (and NFS_CATCHUP16=0): the game's code, nothing changed.

#include "game/game.hpp"
#include "players.hpp"
#include "modern_memory.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace native::catchup16 {

namespace {

constexpr std::uint32_t kDecide = game::AICarController_DecideBoostFactor;
constexpr std::uint32_t kRace = game::TheRaceParameters, kBoost = game::TheRaceParameters_Boost, kDisable = game::CarControllerDisableCatchup;
constexpr std::uint32_t kNumPlayers = game::Player_NumPlayers;
constexpr std::uint32_t kCarRacingCar = 0x1Cu, kPlayerMyCar = 0x4u, kRacePosition = 0x0Au;  // the same in both builds
bool g_reentry = false;

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_CATCHUP16"); return !(e && *e == '0'); }();
    return v && native::modern_memory::limits_on();
}

std::uint32_t racing_car_of(std::uint32_t car) { return car ? ps2::ld32(car + kCarRacingCar) : 0u; }

std::int8_t scaled(std::int8_t place, int racers) {
    if (place < 1 || place > racers) return place;
    return static_cast<std::int8_t>((place - 1) * 8 / racers + 1);
}

// AICarController::DecideBoostFactor(AICarController*)
bool decide_boost_factor(ps2::Cpu &c) {
    if (g_reentry || !on()) return false;
    const int racers = static_cast<int>(ps2::ld32(kRace + 0x30u)) + static_cast<int>(ps2::ld32(kRace + 0x34u));  // NumPlayerCars + NumAICars
    if (racers <= 8 || ps2::ld32(kNumPlayers) != 1 || !ps2::ld32(kBoost) || ps2::ld32(kDisable)) return false;
    const std::uint32_t mine = racing_car_of(ps2::ld32(c.r[4].w[0]));  // AICarController::pCar (+0)
    const std::uint32_t player = ps2::ld32(native::players::by_index());
    const std::uint32_t theirs = player ? racing_car_of(ps2::ld32(player + kPlayerMyCar)) : 0u;
    if (!mine || !theirs || mine == theirs) return false;
    const auto my_place = static_cast<std::int8_t>(ps2::ld8(mine + kRacePosition)), their_place = static_cast<std::int8_t>(ps2::ld8(theirs + kRacePosition));
    ps2::st8(mine + kRacePosition, static_cast<std::uint8_t>(scaled(my_place, racers)));
    ps2::st8(theirs + kRacePosition, static_cast<std::uint8_t>(scaled(their_place, racers)));
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry = true;
        ps2::call(c, kDecide, 32);
        g_reentry = false;
    }
    c.r[31] = ra;
    ps2::st8(mine + kRacePosition, static_cast<std::uint8_t>(my_place));
    ps2::st8(theirs + kRacePosition, static_cast<std::uint8_t>(their_place));
    static bool told = false;
    if (!told) {
        told = true;
        std::fprintf(stderr, "[limits] catch-up: %d racers on the game's 8-place tables (NFS_CATCHUP16=0: off)\n", racers);
    }
    return true;
}

}  // namespace

}  // namespace native::catchup16

NFS_NATIVE(game::AICarController_DecideBoostFactor_hook, "AICarController::DecideBoostFactor", native::catchup16::decide_boost_factor);
