// Debug handling's native simulation features (sim_handling.cpp): the hooked ones work by themselves; this one is ticked
#pragma once

namespace native::sim_handling {

// sim.exit_grip: the exit grip boost on the throttle after a long brake (once a frame, in a race)
void exit_drive();
// sim.max_yaw: the player's yaw rate held to that many deg/s (once a frame, in a race)
void yaw_cap();

}  // namespace native::sim_handling
