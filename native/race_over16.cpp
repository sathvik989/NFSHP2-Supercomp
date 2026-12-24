// H69: the end of a race with more than 8 racers (Modern mode's raised limits, H48c). FrontendDatabase::TheRaceIsOver
// (0x001858B8) fills Fred.TransientStatsTable through TransientStats::Construct (0x00185320), which walks
// pRace->pRacingCars[NumRacingCars] into TransientStats::Stats[8] (0x64 bytes each): the results / standings screens read
// those rows (GetDriver, NumStats). Two faults with 16 racers:
// - the table walked is the one at Race +0x624, but with the raised limits the game's pRacingCars lives at Race +0x12C0
//   (native/toggles.txt): these two functions get the Race as an argument, which the register data flow (it follows
//   pCurrentRace and Race's methods) did not see, so they read the old, never written table: bMalloc's fill 0xEEEEEEEE as
//   RacingCar pointers ([mem] reads at 0xEEEEEFxx from TransientStatsElement::Construct, the lead's 22:13 run), and the
//   garbage they gave led to BaseCarSound::ActivateSound calling through a null vtable slot (the crash at frame 21511);
// - Stats[8] holds 8 rows: 16 would run 0x320 bytes into the next field of Fred, ChallengeHighScores (the high score table
//   the memory card keeps).
// With the raised limits this replaces TransientStats::Construct: the rows from the moved table, in its order (the race's
// leadership order), at most 8: every player's car, the others in order while there is room (so a player finishing 16th
// still has his row; its FinishPosition says 16). Each row is the game's own TransientStatsElement::Construct. Original:
// the game's code (the hook returns at once).
// H70: what the results screen makes of these rows (RaceResultsScreen::RaceResultsScreen, beta 0x001DC838 / release
// 0x001DFFE8, the same logic): it walks Stats[0 .. NumStats) into the objects POS_1 .. POS_<NumStats> (then hides the
// rest up to POS_8), and the POS text is the row's own FinishPosition ("%2d" of Stats[i] +0), not the row number: so
// a player who finished 9th-16th is row 8 here (the first 7 others before him) and the screen shows "16" there. No POS_9
// is asked for (NumStats <= 8), and the Flailer setters skip an object they do not find anyway (FindFlailerObject null).
// The tournament standings (TourneyStandingsScreen, all NumRacingCars rows) are not reachable from the full grid.

#include "game/game.hpp"
#include "modern_memory.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace native::race_over16 {

namespace {

constexpr std::uint32_t kElementConstruct = game::TransientStatsElement_Construct;
constexpr std::uint32_t kNumRacingCars = 0x18u, kRacingCarsMoved = 0x12C0u;  // Race (with the raised limits: toggles.txt)
constexpr std::uint32_t kStats = 0x0Cu, kStatSize = 0x64u, kMaxStats = 8u;   // TransientStats: NumStats +0, Stats[8] +0xC

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_RACE_OVER16"); return !(e && *e == '0'); }();
    return v && native::modern_memory::limits_on();
}

// RacingCar::GetPlayer (inline here): RacingCar::pCar (+0) -> Car::pPlayer (+0x18)
bool has_player(std::uint32_t racing_car) {
    const std::uint32_t car = racing_car ? ps2::ld32(racing_car) : 0u;
    return car && ps2::ld32(car + 0x18u) != 0;
}

// TransientStats::Construct(TransientStats*, Race*)
bool transient_stats_construct(ps2::Cpu &c) {
    if (!on()) return false;
    const std::uint32_t self = c.r[4].w[0], race = c.r[5].w[0];
    if (!self || !race) return false;
    const std::int32_t n = static_cast<std::int32_t>(ps2::ld32(race + kNumRacingCars));
    std::uint32_t players = 0;
    for (std::int32_t i = 0; i < n; ++i) players += has_player(ps2::ld32(race + kRacingCarsMoved + static_cast<std::uint32_t>(i) * 4u)) ? 1u : 0u;
    const std::uint32_t others_room = players < kMaxStats ? kMaxStats - players : 0u;
    const ps2::Reg128 ra = c.r[31];
    ps2::NoUnwind hold;
    ps2::st32(self, 0);
    std::uint32_t rows = 0, others = 0;
    for (std::int32_t i = 0; i < n && rows < kMaxStats; ++i) {
        const std::uint32_t rc = ps2::ld32(race + kRacingCarsMoved + static_cast<std::uint32_t>(i) * 4u);
        if (!rc) continue;
        if (!has_player(rc)) {
            if (others >= others_room) continue;
            ++others;
        }
        c.r[4].sd[0] = static_cast<std::int32_t>(self + kStats + rows * kStatSize);
        c.r[5].sd[0] = static_cast<std::int32_t>(rc);
        ps2::call(c, kElementConstruct, 32);
        ps2::st32(self, ++rows);
    }
    c.r[31] = ra;
    static int told = 0;
    if (told++ < 4) std::fprintf(stderr, "[limits] race over: %d racers, %u result rows (the players' and the first others)\n", static_cast<int>(n), rows);
    return true;
}

}  // namespace

}  // namespace native::race_over16

NFS_NATIVE(game::TransientStats_Construct_hook, "TransientStats::Construct", native::race_over16::transient_stats_construct);
