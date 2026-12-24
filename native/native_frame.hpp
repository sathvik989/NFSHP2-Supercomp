#pragma once

// Phase 2a: records the game's eModel::Render calls for one game frame and renders them natively (software, for
// comparison with the emulated frame) at the frame boundary. NFS_NATIVE_DUMP=dir enables it; frames are written as
// dir/native_<emulator frame>.ppm whenever the emulator frame passes a multiple of NFS_NATIVE_EVERY (default 300).

#include <cstdint>

namespace native {

void record_model(std::uint32_t model, std::uint32_t local_to_world, std::uint32_t light_context, std::uint32_t flags);
void end_frame();  // called at eDisplayFrame
bool frame_capture_enabled();

}
