// Route barriers opened in Modern mode (barriers.cpp, NFS_OPEN_BARRIERS), and the roads past them given collision.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace ps2 { struct Cpu; }
namespace native::barriers {

void frame(ps2::Cpu &c);  // at eDisplayFrame (render_hooks.cpp)
void reload_track_file();  // H78: F7, the track editor's file read again (road_collision.inc)

// The collision the road builder made or changed, for the translucent view of it (compose.cpp, NFS_SHOW_WALLS): its
// walls (new guardrail walls, the route edges it capped) red, its ground faint red, the route's ground in the same
// squares faint blue. Each 4 world-space corners in strip order (a wall: P bottom, P top, Q bottom, Q top). Empty when
// the loaded collision is not the extended one, or the view is off.
struct ShownQuad {
    std::array<float, 12> v;
    std::uint8_t r, g, b, a;
};
const std::vector<ShownQuad> &shown_walls();
// the view on / off (the track editor's select button; NFS_SHOW_WALLS=0 starts it off)
void set_walls_shown(bool on);
bool walls_shown();
unsigned long long display_frames();  // eDisplayFrames so far (the walls are drawn once per view per frame)
// the game's own collision polygons: those numbered below this in the tree (the extended one adds ours after them); 0: not built
std::uint32_t game_polygon_count();
// a wall polygon's foot (a -> b) taken by a cut (c0 -> c1): it runs along the cut's line (both ends within 1.5 units of
// it) and overlaps the cut's stretch (a long wall polygon is taken by a short cut over it)
bool wall_on_cut(float ax, float ay, float bx, float by, float c0x, float c0y, float c1x, float c1y);
// a polygon (n corners) clipped to the stretch ulo..uhi along c0 -> c1 (0 at c0, 1 at c1): its corners into out, their count
// (0: nothing in it) - a cut's stretch of a wall, and what is left either side
int clip_span(const float in[][3], int n, float c0x, float c0y, float c1x, float c1y, float ulo, float uhi, float out[8][3]);
// a polygon of the extended tree that is what a cut left of one of the game's own walls
bool game_wall_piece(std::uint32_t poly);

}
