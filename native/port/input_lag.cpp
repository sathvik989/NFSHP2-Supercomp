// PS2_INPUT_LAG (runtime ps2/input_lag.hpp): the game's reaction to a press, for the input lag chain. The signal is player 1's
// car driver: what the game made of the pad this frame (CarDriver Steering, Throttle, Brake, EBrake, NitroFlag; the player's
// joystick handlers set them; not the gears, which an automatic gearbox changes by itself). When any of them differs from the last frame, the game reacted in this frame.
// Only in a race (no player car in the front end: menu presses are reported with "no reaction").
// Read only: nothing here reaches game state.

#include "port/input_lag.hpp"
#include "players.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/input_lag.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstring>

namespace native::port {

namespace {
constexpr std::uint32_t kPlayerCar = 0x04;               // Car *Player::MyCar
constexpr std::uint32_t kCarDriver = 0x2C;               // CarDriver *Car::pCarDriver
constexpr std::uint32_t kDriverInputs = 0x210;           // Steering (bAngle), Throttle, Brake, EBrake
constexpr std::uint32_t kDriverInputBytes = 0x10;
constexpr std::uint32_t kDriverNitro = 0x228;            // bool NitroFlag (a word)
}

void input_lag_frame() {
    if (!ps2::input_lag::on()) return;
    static std::uint32_t last_driver = 0;
    static std::uint8_t last[kDriverInputBytes + 4] = {};
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_number());
    const std::uint32_t car = player ? guest::rd<std::uint32_t>(player + kPlayerCar) : 0;
    const std::uint32_t driver = car ? guest::rd<std::uint32_t>(car + kCarDriver) : 0;
    if (!driver) {
        last_driver = 0;
        return;
    }
    std::uint8_t now[kDriverInputBytes + 4];
    for (std::uint32_t i = 0; i < kDriverInputBytes; ++i) now[i] = guest::rd<std::uint8_t>(driver + kDriverInputs + i);
    for (std::uint32_t i = 0; i < 4; ++i) now[kDriverInputBytes + i] = guest::rd<std::uint8_t>(driver + kDriverNitro + i);
    if (driver == last_driver && std::memcmp(now, last, sizeof now) != 0) ps2::input_lag::reaction(ps2::frame_count());
    last_driver = driver;
    std::memcpy(last, now, sizeof now);
}

}
