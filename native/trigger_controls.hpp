// The beta's trigger controls (R2 / L2 analog throttle / brake) in Modern mode (trigger_controls.cpp)
#pragma once

namespace native::trigger_controls {

// once a tick (render_window.cpp's ServiceResourceLoading hook): the tables in Modern mode, the pedals' calibration by
// the players' chosen configuration
void tick();

}  // namespace native::trigger_controls
