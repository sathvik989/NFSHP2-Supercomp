#pragma once

// Every primitive the emulated GS rasterises, for counting what still reaches it (a game port's leftovers).

#include <cstdint>

namespace ps2::gs::gpu {

// On the GS thread, per primitive: the GIF path it came by (1 VU1 / XGKICK, 2 VIF DIRECT, 3 GIF DMA / PATH3; 0 unknown),
// its PRIM type and the context's TEX0 / FRAME. Null (the default): off.
struct EmulatedPrim {
    int path;
    std::uint32_t prim;
    std::uint64_t tex0, frame;
};
void set_primitive_hook(void (*hook)(const EmulatedPrim &prim));

}
