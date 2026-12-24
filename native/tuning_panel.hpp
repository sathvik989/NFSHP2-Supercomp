// The handling panel over the pause menu (Modern mode; L1 while paused in a race): the tuning file's handling values, live
// (tuning_panel.cpp)
#pragma once

namespace native::tuning_panel {

// every tick (render_window.cpp, beside trigger_controls::tick)
void tick();
// its panel is up (or closing): the car changer stays shut meanwhile
bool is_open();

}  // namespace native::tuning_panel
