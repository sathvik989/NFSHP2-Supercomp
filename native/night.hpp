// The night mode (RAY_TRACING_PLAN.md 37, the lead 2026-11-22): a night track (new_tracks.cpp 69) is drawn as night - the
// render-side grade on the game's own colours (the world's prelit vertex colours, its fog, the light contexts' sun and
// ambient), the game's lamps and flares as they are. Render only: the game's state is not touched.
#pragma once

#include <array>

namespace native::night {

// the game thread, each model drawn: on a night track the loaded track's TrackInfo (CurrentTrackInfo, the route's own
// chunk - not the track list's copy) says night (TimeOfDay 3): the game's head lamps and their flares on (CarE: TimeOfDay
// 2 / 3), as on the game's own night tracks
void game_tick();
// the game thread (compose.cpp): a street lamp's head at world (x, y, z) drawn this frame - its glow, the game's own light
// flare (the tunnel lamps' kind, type 9), added once to the loaded track's flare pack
void street_head(float x, float y, float z);
// this tick: a night track (compose.cpp asks once a model; NFS_NIGHT=1 forces it on any track, a test aid)
bool on();
// the grades (r g b multipliers): the prelit world and its fog, the lights' directional colours, their ambient
// (NFS_NIGHT_WORLD / NFS_NIGHT_LIGHT / NFS_NIGHT_AMBIENT: "r,g,b")
const std::array<float, 3> &world();
const std::array<float, 3> &light();
const std::array<float, 3> &ambient();

}  // namespace native::night
