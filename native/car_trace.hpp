// Car trace (car_trace.cpp): the player's car against the collision under it, logged when it falls or is reset.
#pragma once

namespace ps2 { struct Cpu; }

namespace native::car_trace {

void frame();  // at eDisplayFrame (render_hooks.cpp)
void autodrive(ps2::Cpu &c, bool lan = false);  // NFS_AUTODRIVE=1: the player's car driven by the game's AI (eDisplayFrame)
void teleport(ps2::Cpu &c);   // NFS_TELEPORT: the player's car put at a place once (a test aid)

}
