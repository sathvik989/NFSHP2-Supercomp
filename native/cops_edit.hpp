// The cops' places laid by hand (H113, the lead 2026-11-23): the track editor's COPS tool saves a track's speed traps,
// roadblocks and landmarks in track_editor/cops<N>.txt; the game uses them in place of the track file's as the track
// loads (Modern mode, any track). cops_edit.cpp has the layouts.
#pragma once

#include <array>
#include <string>
#include <vector>

namespace native::cops_edit {

struct Trap {
    std::string name;
    float x = 0, y = 0;
    bool forward_start = false, reverse_start = false;  // Be A Cop's player cop starts here (that race direction)
};
struct Block {
    std::string name;
    float x = 0, y = 0;
    int direction = 0;  // 0 both ways, 1 forward races only, 2 reverse only
    int spike_side = 0, difficulty = 0;
    bool closure = false;  // RoadClosureSpot
};
struct Landmark {
    int type = 0;  // the cops' speech names the place (the location's list)
    bool uncloak = false;
    std::vector<std::array<float, 2>> verts;  // 3..6
};
struct Set {
    std::vector<Trap> traps;
    std::vector<Block> blocks;
    std::vector<Landmark> landmarks;
    bool empty() const { return traps.empty() && blocks.empty() && landmarks.empty(); }
};

std::string file_of(int track);  // <NFS_TRACK_DIR>/cops<track>.txt
bool exists(int track);
Set read(int track);
void write(int track, const Set &set);
Set loaded();  // what the game has loaded now (tCopManager::SpeedTrapData / RoadblockData, LandmarkData)
// the height of the route point (any route) nearest (x, y) - where the editor draws a trap or roadblock - or z
float route_z(float x, float y, float z);
void dump_kept();  // NFS_COPS_DUMP=1: the traps / roadblocks the cop manager kept (each frame; acts once per race)

}  // namespace native::cops_edit
