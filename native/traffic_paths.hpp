// Traffic paths laid by hand (H112 part B, the lead 2026-11-23): the track editor's TRAFFIC tool saves them per track in
// track_editor/traffic<N>.txt; the game builds them into the track's traffic routes as the track loads (Modern mode, any
// track). traffic_paths.cpp has the rules.
#pragma once

#include <array>
#include <string>
#include <vector>

namespace native::traffic_paths {

// a path the lead laid: its points on the ground in the order traffic drives them
struct Path {
    bool against = false;  // the oncoming routes (60..69) - else the routes with the forward race (50..59)
    bool branch = false;   // taken half the time beside the old way - else it replaces the old way between its joins
    std::vector<std::array<float, 3>> pts;
};
// a stretch of a traffic route taken out (between the route points nearest a and b, on one route)
struct Cut {
    std::array<float, 3> a{}, b{};
};
struct Set {
    std::vector<Path> paths;
    std::vector<Cut> cuts;
    bool empty() const { return paths.empty() && cuts.empty(); }
};

std::string file_of(int track);  // <NFS_TRACK_DIR>/traffic<track>.txt
Set read(int track);
void write(int track, const Set &set);

// the loaded track's traffic routes for the editor's view: each route's points (x y z) and whether it is an oncoming one
struct Shown {
    int number = 0;
    bool against = false;
    std::vector<std::array<float, 3>> pts;
};
std::vector<Shown> traffic_routes();
// the same for the racing routes (0..49, type 0): the track editor's LINE tab
std::vector<Shown> racing_routes();

}  // namespace native::traffic_paths
