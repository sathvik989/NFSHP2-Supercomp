// New tracks in Modern mode (new_tracks.cpp): 67 "Palm City Street", 68 "Parkland Curve", 69 route 65 at night.
#pragma once

#include <cstdint>
#include <memory>

#include "ps2/cpu.hpp"

namespace native { struct SolidMesh; }

namespace native::new_tracks {

bool racing_new_track();  // Modern, and the race's track is one of the new ones
// the race's new track's barrier points (world x, y), up to room; 0 for any other track
int barrier_points(float (*out)[2], int room);
// the track select's 3D map of the selected new track (track_editor/stitched/TRACK<n>_MINI.bin), for the model job of a
// solid named TRACK.._MINI: a mesh of `strips` strips with the map in strip `fill`; null: the game's own model
std::shared_ptr<const native::SolidMesh> mini_mesh(std::uint32_t solid, std::uint32_t name_hash, std::size_t strips, std::size_t fill);
// the track select's third time-of-day name (the snow choice's "Snow"): called with every screen a FlailerMenu is built on
void add_tod_item(ps2::Cpu &c, std::uint32_t screen_hash);
bool racing_night_track();
bool night_locked();  // the track select's choice is Palm City Night and ray tracing is not live (its Locked panel, no race)
void front_end_gone();  // the front end is unloaded: the track select's current track is freed memory (hud4.cpp, at the game's leak check)
bool racing_snow_track();  // the race's track is a snow copy (77: National Forest in snow) - weather.cpp's snow on
bool racing_stitched_track();
// a time-of-day copy's layout (71 -> 70, 74 -> 68 ...: the editor's files, the records are the layout's); else the track
int layout_of(int track);
bool keeps_route_walls(int track);  // (its route walls never capped / taken out by the road builder)
std::uint32_t text(std::uint32_t id);  // a new track's name text (GetTranslatedString), else 0  // (H111) in a race on a stitched track (70: its own route file, scripts/stitch_track.py)  // in a race on a night track (69: the night mode's own track)

}
