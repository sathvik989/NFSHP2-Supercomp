#pragma once

// GS marker writes for a game port's native renderer. A write to GS register 0x7F (the hardware's NOP register, which
// the GS ignores) calls the registered handler on the GS thread, in GS command order, with the draw context that is
// current at that point. A game puts such a write into its own display lists to have native drawing happen exactly
// where the original primitives would have been drawn.

#include <cstdint>

namespace ps2::gs {

struct MarkerContext {
    std::uint64_t value;                                // the 64-bit data written to register 0x7F
    std::uint64_t frame, zbuf, test, scissor, xyoffset; // registers of the context the current PRIM selects
    std::uint64_t alpha, fba;
};

using MarkerHandler = void (*)(const MarkerContext &context);
void set_marker_handler(MarkerHandler handler);

}
