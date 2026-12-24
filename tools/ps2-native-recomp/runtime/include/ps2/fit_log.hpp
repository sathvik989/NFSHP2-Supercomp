#pragma once

// What the game was given and what it made of it, for comparing two machines (H150 A2: the console against the PC, the same
// stress drive; scripts/fit_compare.py). PS2_FIT_DIR=<folder>: on. Reads only - the game's state is not touched.
//   fit_inputs.log   a line a field ("f <frame> <emulated cycles> <pad 1 buttons, axes> <pad 2 ...>") and a line a disc read
//                    ("r <frame> <emulated cycles> <sector> <count> <sum of the bytes>")
//   fit_memory.log   main memory in 64 KB pieces, each summed once every 60 fields, 1/60 of them a field (no copy, no
//                    stall: "m <frame> <first piece> <sum> <sum> ..."); piece -1 the scratchpad. The same pieces at the same
//                    frames on every machine, so line against line is a fair comparison
//   fit_math.log     the C library's float functions over the same inputs, summed in 64 blocks each (made once, on a thread)

#include <cstddef>
#include <cstdint>

namespace ps2::fit {
bool on();
void field(std::uint64_t frame, std::uint64_t cycles, const void *pads, std::size_t pads_size);
void disc_read(std::uint64_t frame, std::uint64_t cycles, std::uint32_t sector, std::uint32_t count, const void *data, std::size_t bytes);
}  // namespace ps2::fit
