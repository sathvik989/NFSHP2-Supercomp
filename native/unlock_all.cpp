// H65: Modern mode, everything unlocked: every car and every track the game can unlock is unlocked, through the game's
// own two questions, so nothing is written to the memory card (the unlock state there stays the player's own).
//
// - IsCarUnlocked(CarType, GameTypes) (beta 0x00244808, the release's the same code) decides for each car type whether it
//   is a reward that has been earned: a task reward (IsCarATaskReward, TaskRewardsIsCarUnlocked), and outside Be a Cop an
//   event-tree reward (IsCarAnEventReward, EventTreeIsCarUnlocked) or a points reward (IsCarAPointsReward,
//   PointsRewardsIsCarUnlocked); any other car is "not unlocked" (its CarTypeInfo InitialLockStatus decides: the starting
//   cars visible, the cop / traffic cars hidden). Here: a car that is one of those rewards is unlocked; the others keep the
//   game's answer (false), so cop and traffic cars stay out of the racing lists as in the game.
//   Its callers: FrontendDatabase::MakeChallengeCarsAvailable (the car availability the car select shows), the end-of-race
//   unlock check (EndGameScreens: a car already unlocked gives no unlock message), GetNumCarsUnlocked / GetNumCopCarsUnlocked
//   (statistics). None of them saves it.
// - IsTrackUnlocked(int, eTrackDirection) (beta 0x00244CB0, the same in the release) answers true for a track that is not an
//   event reward and the event tree's state for one that is: here true for every track and direction (the track select,
//   FrontendDatabase's track lists, the main menu). Unavailable tracks (IsTrackUnavailable: circuits in lap knockout / Be a
//   Cop) stay unavailable: that is a mode rule, not a lock.
// Not done: the event tree's events themselves (tournament nodes) stay as the card has them.
// Original mode (and NFS_UNLOCK_ALL=0): both hooks return at once, the game's code runs.

#include "events.hpp"
#include "game/game.hpp"
#include "modern_mode.hpp"
#include "release_build.hpp"
#include "settings_menu.hpp"
#include "unlock_all.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace native::unlock_all {

namespace {

constexpr std::uint32_t kIsCarATaskReward = game::IsCarATaskReward, kIsCarAnEventReward = game::IsCarAnEventReward,
                        kIsCarAPointsReward = game::IsCarAPointsReward;
constexpr std::uint32_t kBeACop = 7;  // GameTypes FRED_CHALLENGE_GAME_BE_A_COP

bool on() {
    static const bool v = [] {
        const char *e = std::getenv("NFS_UNLOCK_ALL");
        // (cut 1, RELEASE_CUTS.md A1; the lead 2026-12-24: "Yes we remove the unlock everything, keeping those 3 cars") not in the
        // release: the game's own cars and tracks earned as in 2002, ours by the events file's rewards (file_car / file
        // tracks above stay on); the SL 55 AMG, TVR Tuscan and Corvette ZR-1 are no reward of the file: open as added cars are
        // (the lead 2026-12-25: "The graphics page is the end all say all") the development build no longer unlocks by itself: only
        // NFS_UNLOCK_ALL=1 (tests) does besides the page
        const bool u = native::modern_mode::on() && e && *e == '1';
        if (u) std::fprintf(stderr, "[unlock] Modern mode: every car and track unlocked (NFS_UNLOCK_ALL=1)\n");
        return u;
    }();
    // the Graphics page's Unlock All, in every build (the release's and the development build's alike), asked each time (it changes live)
    const bool page = native::modern_mode::on() && native::settings_menu::everything_unlocked();
    static int told = -1;
    if (told != static_cast<int>(page)) told = page, std::fprintf(stderr, "[unlock] the Graphics page's Unlock All: %s\n", page ? "on - every car and track open" : "off");
    return v || page;
}

void returns(ps2::Cpu &c, std::uint32_t v) { c.r[2].sd[0] = static_cast<std::int32_t>(v); }

// a game question about a car type: its bool answer (a NoUnwind call)
bool ask(ps2::Cpu &c, std::uint32_t fn, std::uint32_t a0, std::uint32_t a1) {
    const ps2::Cpu saved = c;
    bool answer = false;
    {
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(a0);
        c.r[5].sd[0] = static_cast<std::int32_t>(a1);
        ps2::call(c, fn, 32);
        answer = (c.r[2].w[0] & 0xFFu) != 0;
    }
    c = saved;
    return answer;
}

// (the lead 2026-12-13: "add a reward section to the event editor ... an override or parallel (either my condition or the
// game condition met unlocks it) setting") a car / track the events file makes a reward (events.cpp file_reward) follows
// the file, Modern's "everything unlocked" or not: unlocked when one of its file rewards is earned, or - when one says
// "or the game's own condition" - when the GAME's own code says so: its real function, run with the file's rewards out
// of the events' lists (so it sees the disc's tree and the card's progress only).
bool g_asking_game = false;  // (the game's own IsCarUnlocked / IsTrackUnlocked running from here: the hooks step aside)
bool game_says(ps2::Cpu &c, std::uint32_t fn, std::uint32_t a0, std::uint32_t a1) {
    native::events::hide_file_rewards(true);
    g_asking_game = true;
    const bool answer = ask(c, fn, a0, a1);
    g_asking_game = false;
    native::events::hide_file_rewards(false);
    return answer;
}
// 0: the file has no reward for it; 1 locked; 2 unlocked
int file_car(ps2::Cpu &c, std::uint32_t car, std::uint32_t game_type) {
    const int f = native::events::file_reward(c, false, static_cast<int>(car), 0);
    if (!f) return 0;
    return (f & 1) || ((f & 2) && car < 64u && game_says(c, game::IsCarUnlocked_hook, car, game_type)) ? 2 : 1;
}

// IsCarUnlocked(CarType, GameTypes): a reward car is unlocked
bool is_car_unlocked(ps2::Cpu &c) {
    if (g_asking_game || !native::modern_mode::on()) return false;
    if (const int f = file_car(c, c.r[4].w[0], c.r[5].w[0])) {
        static int said = 0;
        if (said++ < 12) std::fprintf(stderr, "[unlock] car %u (game type %u): a reward of the events file - %s\n", c.r[4].w[0], c.r[5].w[0], f == 2 ? "unlocked" : "locked");
        returns(c, f == 2 ? 1u : 0u);
        return true;
    }
    if (!on()) return false;
    const std::uint32_t car = c.r[4].w[0], game_type = c.r[5].w[0];
    const bool reward = ask(c, kIsCarATaskReward, car, game_type) ||
                        (game_type != kBeACop && (ask(c, kIsCarAnEventReward, car, 0) || ask(c, kIsCarAPointsReward, car, 0)));
    returns(c, reward ? 1u : 0u);
    return true;
}

// IsTrackUnlocked(int, eTrackDirection): every track, both ways
bool is_track_unlocked(ps2::Cpu &c) {
    if (g_asking_game || !native::modern_mode::on()) return false;
    const std::uint32_t track = c.r[4].w[0], dir = c.r[5].w[0];
    if (const int f = native::events::file_reward(c, true, static_cast<int>(track), dir ? 1 : 0)) {
        const bool open = (f & 1) || ((f & 2) && game_says(c, game::IsTrackUnlocked_hook, track, dir));
        static int said = 0;
        if (said++ < 12) std::fprintf(stderr, "[unlock] track %u %s: a reward of the events file - %s\n", track, dir ? "backward" : "forward", open ? "unlocked" : "locked");
        returns(c, open ? 1u : 0u);
        return true;
    }
    if (!on()) return false;
    returns(c, 1);
    return true;
}

}  // namespace

// (new_cars.cpp's GetCarStatus) a car the events file makes a reward and that is not earned yet: locked, shown. This is what
// locks a car the game itself never locks (a starting car, a car we added: IsCarUnlocked's "no" leaves those open)
bool car_locked_by_file(ps2::Cpu &c, std::uint32_t car) {
    if (g_asking_game || !native::modern_mode::on()) return false;
    const ps2::Cpu saved = c;
    const bool locked = file_car(c, car, 3) == 1;  // (FRED_CHALLENGE_GAME_SINGLE_RACE, as the end-of-race check asks)
    c = saved;
    return locked;
}

// (2026-12-23, the lead's R1: "You have 32 out of 49 cars" after winning a car of ours) the reward screen's count (ShowNumCarsUnlocked)
// and the statistics: GetNumCarsUnlocked(usage) / GetNumCarsAvailable(usage) / GetNumCopCarsUnlocked() / GetNumCopCarsAvailable()
// walk the first 64 car types only; ours are 64 and up. Modern mode: the same rules over every loaded car type (an empty name: none,
// as the cut cars' numbers), and a car the events file still locks is not counted as unlocked (ours start "open" in InitialLockStatus).
namespace {
constexpr std::uint32_t kCarTypeInfoSize = 0x560u, kMaxCarTypes = 192u;
int count_cars(ps2::Cpu &c, std::uint32_t usage, bool unlocked, bool cop) {
    const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
    if (!array) return 0;
    int n = 0;
    for (std::uint32_t t = 0; t < kMaxCarTypes; ++t) {
        const std::uint32_t info = array + t * kCarTypeInfoSize;
        if (!ps2::ld8(info) || ps2::ld32(info + 0x538u) != usage) continue;  // CarTypeName, UsageType
        if (!unlocked) { ++n; continue; }
        if (car_locked_by_file(c, t)) continue;
        if (cop) {  // (the game's: the cop status +0x540 - 1 locked shown and unlocked for Be a Cop, or 0 open)
            const std::uint32_t status = ps2::ld32(info + 0x540u);
            if ((status == 1u && ask(c, game::IsCarUnlocked_hook, t, kBeACop)) || status == 0u) ++n;
        } else {  // (the game's: unlocked for any game type, or InitialLockStatus +0x53C open)
            // (2026-12-24, the release's unlocks: "Cars Unlocked: 52/94" with 10 open) asked for each game type the car select
            // has (GameTypes 0 .. 6, Be a Cop's own count is the cop one): game type -1 read past the game's tables and answered
            // yes for most locked cars (hidden while everything was unlocked)
            bool open = ps2::ld32(info + 0x53Cu) == 0u;
            for (std::uint32_t g = 0; !open && g < kBeACop; ++g) open = ask(c, game::IsCarUnlocked_hook, t, g);
            if (open) ++n;
        }
    }
    return n;
}
constexpr std::uint32_t kRacing = 0, kCop = 1;  // CarUsageType: CAR_USAGE_TYPE_RACING / _COP
bool num_cars_unlocked(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return false;
    returns(c, static_cast<std::uint32_t>(count_cars(c, c.r[4].w[0], true, false)));
    return true;
}
bool num_cars_available(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return false;
    returns(c, static_cast<std::uint32_t>(count_cars(c, c.r[4].w[0], false, false)));
    return true;
}
bool num_cop_cars_unlocked(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return false;
    returns(c, static_cast<std::uint32_t>(count_cars(c, kCop, true, true)));
    return true;
}
bool num_cop_cars_available(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return false;
    returns(c, static_cast<std::uint32_t>(count_cars(c, kCop, false, true)));
    return true;
}
[[maybe_unused]] constexpr std::uint32_t kRacingUnused = kRacing;
}  // namespace

}  // namespace native::unlock_all

NFS_NATIVE(game::GetNumCarsUnlocked_hook, "GetNumCarsUnlocked", native::unlock_all::num_cars_unlocked);
NFS_NATIVE(game::GetNumCarsAvailable_hook, "GetNumCarsAvailable", native::unlock_all::num_cars_available);
NFS_NATIVE(game::GetNumCopCarsUnlocked_hook, "GetNumCopCarsUnlocked", native::unlock_all::num_cop_cars_unlocked);
NFS_NATIVE(game::GetNumCopCarsAvailable_hook, "GetNumCopCarsAvailable", native::unlock_all::num_cop_cars_available);
NFS_NATIVE(game::IsCarUnlocked_hook, "IsCarUnlocked", native::unlock_all::is_car_unlocked);
NFS_NATIVE(game::IsTrackUnlocked_hook, "IsTrackUnlocked", native::unlock_all::is_track_unlocked);
