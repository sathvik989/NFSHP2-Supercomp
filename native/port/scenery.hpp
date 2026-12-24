#pragma once

// The native scenery traversal (port/scenery.cpp, NFS_NATIVE_SCENERY).

#include "ps2/cpu.hpp"

namespace native::port {

void scenery_note_model_render(ps2::Cpu &c);  // the eModel::Render hook, first (the check notes StuffScenery's calls)
void scenery_frame();                         // the eDisplayFrame hook (the check's last comparisons of a frame)

}
