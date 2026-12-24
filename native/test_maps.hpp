// Extras > Test Map 1 / 2 / 3 (the lead, 2026-12-19): a free run on a track with the look he tuned for it, kept in tuning/test_maps/<n>_<track>/ and
// acting only in the race started from that menu item; every other race is as it was. Modern mode.
#pragma once

#include <string>

namespace native::test_maps {

constexpr int kCount = 3;
int track(int map);  // 1 .. 3: the game's track number (46 Autumn Crossing, 63 / 66 Tropical Circuit by day / at sunset)

// the test map being driven (1 .. 3), 0: none. Set when its menu item is picked, 0 again back at the main menu. Any thread
int session();
void set_session(int map);

// in a session: its folder's file of this name ("route46.txt", "track_shadows.txt", "46_4.txt") when it is there, else ""
std::string file(const char *name);
// the session's folder ("" outside one)
std::string folder();
// the lightings' folder (bakes/looks): NFS_BAKE_DIR, else the data root's own when it is there (the test maps need no switch), else ""
const std::string &looks();
// NFS_BAKE_DIR was given: the bake on every track with a file in tuning/bake, as before the test maps (the workbench's tools)
bool everywhere();

}  // namespace native::test_maps
