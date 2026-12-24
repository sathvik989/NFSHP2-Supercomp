// Gran Turismo 3's engine sound for car 67 "Porsche 911 GT3" (gt3_engine.cpp).
#pragma once

#include <cstdint>

namespace native::gt3_engine {

void frame();                   // at eDisplayFrame (render_hooks.cpp): the player's car's rpm and throttle
bool replaces_engine_sound(std::int32_t type);  // Modern, NFS_GT3_SOUND not 0 and the car's GT3 banks found: its engine sound is ours

}
