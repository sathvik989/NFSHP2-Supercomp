#pragma once

// PS2_INPUT_LAG's game-side signal for NFSHP2 (port/input_lag.cpp; the chain: ps2/input_lag.hpp).

namespace native::port {

void input_lag_frame();  // once per game frame (the eDisplayFrame hook)

}
