#pragma once

// H124 (b), the render -> gameplay coupling experiments (NATIVE_RENDER_COUPLING.md, the release section):
// NFS_COUPLING_SKIP=<item,...> leaves that render work out while a race is in progress (RaceCoordinator state 3), so the
// gameplay oracle (scripts/gameplay_check.sh) tells whether gameplay reads anything it does. Items:
//   display   the whole of eDisplayFrame (the hook's own bookkeeping still runs: the oracle's frame count, the port's frame)
//   scenery   GrandSceneryCullInfo::StuffScenery (the scenery's culling + model draws, each view)
//   hud       Player::RenderHud
//   map       Player::RenderTrackMap
//   lock30    not a skip: the release's 30 fps lock off (LockTo30FPS 0: one vsync a loop), eDisplayFrame's work all kept
//   cars      CarRenderInfo::Render (each car's model, wheels, driver: its ground queries and driver animation)
// Off by default; an experiment switch only (it changes the picture).

namespace native::port {
bool coupling_skip(const char *item);
}
