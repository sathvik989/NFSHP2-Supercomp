// Modern mode's records (RECORDS_PLAN.md; records.cpp): the best race and lap times of every track, by the seven classes, every car's.
#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::records {

bool on();  // Modern with the raised limits: the game's records screens read and write ours, not Fred's

// HighScoreTable::MaybeRecordHighScore(table, race, racing car) into our table: the game's own code, run here
bool record(ps2::Cpu &c);

// a Free Run's lap (ghost.cpp: the game records finished races only) into the lap times of its car's class. instead_of: this run's own earlier entry, taken out
// (0 none). only_first: kept only when it beats the class's best
void lap(ps2::Cpu &c, int track, bool reverse, std::int32_t car_type, std::int32_t time, std::int32_t instead_of, bool only_first = false);

}  // namespace native::records
