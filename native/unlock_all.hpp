#pragma once
// (the lead 2026-12-13, the event editor's rewards) unlock_all.cpp: a car the events file makes a reward of an event and
// that is not earned yet (events.cpp file_reward; with "or the game's own condition": nor unlocked by the game's own rules)
#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::unlock_all {
bool car_locked_by_file(ps2::Cpu &c, std::uint32_t car);
}
