#pragma once

// The gameplay oracle (port/gameplay_oracle.cpp): NFS_GAMEPLAY_LOG / NFS_GAMEPLAY_CHECK.

#include "ps2/cpu.hpp"

namespace native::port {

// LAN play, once per game frame before gameplay_frame (the eDisplayFrame hook): a paused player's car frozen / let go, the gameplay hash for the session
void lan_frame(ps2::Cpu &c);
void gameplay_frame();  // once per game frame (the eDisplayFrame hook)
void gameplay_end();    // the summary, if it was not printed yet

}
