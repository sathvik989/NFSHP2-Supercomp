// The picture's shape (port/widescreen.cpp): --widescreen / NFS_WIDESCREEN=1 is 16:9; NFS_ASPECT=21:9 or 32:9 (or a
// number, width / height) any wider one. The game draws it anamorphic into its 4:3 frame.
#pragma once

namespace native::port {

// the horizontal squeeze of the 3D view and the 2D aspect factors: (4/3) / the picture's aspect: 1 at 4:3, exactly 0.75
// at 16:9 (the --widescreen value, unchanged), 0.5714 at 21:9, 0.375 at 32:9
float wide_factor();
// the culling toggle's flag (modern_memory kWideCullFlag) as Modern mode and the picture's shape say: every loop (a loaded state holds its own)
void set_wide_cull();
// (H155, the Graphics menu) another shape from the next picture on, at the output size the run has; the game thread's
void set_aspect(float aspect);

}  // namespace native::port
