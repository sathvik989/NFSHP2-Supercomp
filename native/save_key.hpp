// The key that turns in the corner while the game is being saved, and beside the four slots of the memory-card menu (H161, SAVE_SYSTEM_PLAN.md section 7):
// the game's own save icon, NFS6.ICO, read from the disc when the program starts. Both modes.
#pragma once

#include <webgpu/webgpu.h>

#include <cstdint>

namespace native::save_key {

// a save has begun: the key turns for 1.5 s. Any thread
void show();
// ... for this long from now
void show_for(double seconds);
// the key twice the corner's, in the middle (the boot's save screens), for this long from now
void show_centre_for(double seconds);

// the memory-card menu is open: four keys, 1 .. 4, `current` turning and lit, the empty ones faint (filled: bit n - 1). Drawn while set again every 0.2 s
void slots(int current, unsigned filled);

// after the display read-out into `picture` (hud_label::encode's parameters), over everything
void encode(WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp);

}  // namespace native::save_key
