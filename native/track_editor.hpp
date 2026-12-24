// The in-game track editor (TRACK_EDITOR_PLAN.md; track_editor.cpp).
#pragma once

#include "barriers.hpp"

#include "ps2/cpu.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace native::track_editor {

// once a tick (port/render_window.cpp, the end of the game's work): F4's edit mode, the camera, the pick, the overlay
void tick(ps2::Cpu &c);
// the box round the piece under the crosshair (world space, translucent: compose.cpp draws it with the walls); empty
// outside edit mode
const std::vector<native::barriers::ShownQuad> &shown_box();

// is this model draw the piece under the crosshair? (compose.cpp: its draws tinted) - one of its SceneryInfo's models,
// its matrix at the instance's position (or 2 units above it: the lifted ones); world-space pieces (no matrix of their
// own: the identity) by the model alone
std::uint32_t highlight(std::uint32_t model, float x, float y, float z);  // 0, or bit 31 | RGB (0: yellow): GpuDraw::highlight
// GrandSceneryCullInfo::StuffScenery(grand, view) (port/scenery.cpp, before the game's runs): the placed barriers' tyre
// wall pieces (and the barrier tool's preview) appended to that view's draw list
void add_scenery(std::uint32_t grand, std::uint32_t view);
// (the same hook) the collision view's anchor for this view: one ePoly::Render3D of ours while it has quads
void draw_overlay_anchor(ps2::Cpu &c);
std::uint32_t anchor_texture();  // a loaded see-through scenery texture (0: none) to hang an overlay draw on
bool overlay_wanted();  // the collision view has quads (edit mode, its tab)
// the placed barriers' walls for the track's extended collision (road_collision.inc): each a vertical quad, P bottom, P top,
// Q top, Q bottom (x, y, z each), both sides
std::vector<std::array<float, 12>> barrier_walls(int track);
// the changed scenery pieces' own collision (road_collision.inc): the track's wall polygons inside a piece's box at
// `from` (rows 9, position 3; its mesh's box lo / hi in its own space, grown) are its own; `remove`: they go (deleted,
// moved, turned); `to`: copies of them at each of these (rows 9, position 3: a moved piece's new place, a copy's)
struct ObjectCollision {
    std::array<float, 12> from{};
    std::array<float, 3> lo{}, hi{};
    bool remove = false;
    std::vector<std::array<float, 12>> to;
};
std::vector<ObjectCollision> object_collision(int track);
// the COLLISION tab's edits for the collision rebuild (road_collision.inc): wall stretches out (x0 y0 x1 y1 z), walls in
// (quads, both sides), ground surfaces changed (the polygon's middle x y z, its new TerrainType)
struct CollisionEdits {
    std::vector<std::array<float, 6>> cuts;    // x0 y0 x1 y1 z, its number (it takes only the walls numbered below it)
    std::vector<std::array<float, 12>> walls;
    std::vector<int> wall_seq;                 // each wall quad's number
    std::vector<std::array<float, 4>> surfaces;
};
CollisionEdits collision_edits(int track);
// (H119, photo mode) the height of the first scenery triangle straight below (x, y, z) within `reach` units (the editor's
// pick: reads the loaded pieces' own triangles, writes nothing); -1e30 when there is none
float ground_below(float x, float y, float z, float reach);
struct Texel { std::uint32_t hash = 0; std::string name; };
Texel texture_at(const float eye[3], const float dir[3]);  // (H159) the scenery texture a ray meets first
// (H159) a car put at a place, standing, its nose along `heading` (radians, atan2(y, x)): the game's own reset
void put_car(ps2::Cpu &c, std::uint32_t car, const float pos[3], float heading);

}  // namespace native::track_editor
