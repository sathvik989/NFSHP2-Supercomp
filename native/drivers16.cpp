// H70 b (Modern mode, 16 racers): every AI its own driver. FrontendDatabase::SetupCarsForRace (beta 0x00183A58) fills a
// stack array racing_character_numbers[8] with the characters 0..7 and gives each racer (the players by preferred gender,
// then every AI) PickCharacterNumberThatIsntRacing(arr, 8, gender) (beta 0x00182610, release 0x001840A0, the same code):
// the first entry not yet taken (-1) that fits the gender, marked taken; with none left it answers 0. So with 15 AI the
// 8th..15th AI all became character 0 (the same driver, name and voice: they follow the character number through the
// DriverInfo). Nothing is written past the array (it only reads and marks its 8 entries), so no overflow.
// With the raised limits, once all 8 are taken the answer goes round the characters again in the game's own pick order
// (0, 1, 2, ..: the array's order), so each character drives at most twice; a call that finds the array full (no entry
// taken: the next race's set-up) starts the round again. Everything else (a free character, a gender match, cops:
// PickCopCharacterNumber) is the game's code. Original: the hook returns at once.

#include "game/game.hpp"
#include "modern_memory.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace native::drivers16 {

namespace {

std::uint32_t g_round = 0;  // answers given after the 8 ran out, this set-up

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_DRIVERS16"); return !(e && *e == '0'); }();
    return v && native::modern_memory::limits_on();
}

// int PickCharacterNumberThatIsntRacing(int *racing_characters_arr, int rc_length, int preferred_gender)
bool pick_character(ps2::Cpu &c) {
    if (!on()) return false;
    const std::uint32_t arr = c.r[4].w[0];
    const std::int32_t n = static_cast<std::int32_t>(c.r[5].w[0]);
    if (!arr || n < 1 || n > 64) return false;
    std::int32_t taken = 0;
    for (std::int32_t i = 0; i < n; ++i) taken += static_cast<std::int32_t>(ps2::ld32(arr + static_cast<std::uint32_t>(i) * 4u)) == -1;
    if (taken == 0) g_round = 0;  // a fresh array: the next race's set-up
    if (taken < n) return false;  // a character is free: the game's pick
    const std::int32_t pick = static_cast<std::int32_t>(g_round++ % static_cast<std::uint32_t>(n));
    c.r[2].sd[0] = pick;
    static int told = 0;
    if (told++ < 8) std::fprintf(stderr, "[limits] driver: the %d characters are all racing, this AI gets character %d\n", n, pick);
    return true;
}

}  // namespace

}  // namespace native::drivers16

NFS_NATIVE(game::PickCharacterNumberThatIsntRacing_hook, "PickCharacterNumberThatIsntRacing", native::drivers16::pick_character);
