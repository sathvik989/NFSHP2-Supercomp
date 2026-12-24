// H51 (TRACK1_PLAN E2): the 2D parts laid out for 16:9 (--widescreen). Off without --widescreen.
#pragma once

#include "gpu_renderer.hpp"

#include <cstdint>
#include <map>
#include <string>

namespace native::hud_layout {

// --widescreen and not NFS_HUD_ANCHOR=0 (NFS_HUD_LOG=1 logs the elements either way)
bool on();

// replace_poly_render, for an aspect-corrected 2D quad (x scaled by the 2D aspect `aspect`, base the screen offset it is
// drawn at): inside a UI element its marker id and x range are kept for the element's one shift at its end; outside one
// the quad is placed by the same rule now (its vertices adjusted)
bool in_element();
const char *element_name();  // the innermost open element's chunk name ("" outside one)
int element_player();  // (H109) the 4-way car select: the player whose screen the open element is on; -1 none
// (H109) the 4-way car select: the open element is the bottom screen's GRID in a quarter (players 2 / 4: drawn as the top
// screen's, compose.cpp)
bool bottom_grid();
void element_quad(std::uint32_t marker, float x0, float x1, float y0, float y1, float aspect, int screen_width);
// eDisplayFrame (the frame's end, before the GS draws its lists): the front end's elements of the frame placed in rows
void frame_end();
// (outside an element only a render target's picture, the rear-view mirror, is moved: anything else stays where it is,
// so a glyph drawn on its own is never moved apart from its neighbours; counted in the log)
void place_quad(GpuDraw::PolyVertex *v, int count, float x0, float x1, float aspect, int screen_width, bool render_target);

// (M-91) pictures of our own on the front end's bitmap objects, by object (chunk) name -> a raw picture file
// (scripts/png_to_rgba.py's format): the car select's GT4 maker badges on its THUMBNAIL_CLOAK_n objects (new_cars.cpp,
// set every frame; empty: none; a key "#XXXXXXXX" names an object by its bStringHash, upper-case hex). While any is set the UI elements' names are followed without --widescreen too.
// replace_poly_render: an element's quads with a picture get it instead of their texture (the object's place, size, fades
// and 16:9 layout stay the game's), fitted into the quad with its aspect kept
struct ObjectPicture {
    std::string file;
    std::uint32_t border = 0;  // 0xFFRRGGBB: NFS's class frame in that colour round it (1 px border, the top left wedge); 0 none
    bool grow = false;         // the car select carousel's spare tile (23 x 17): grown to NFS's car tile (22 tall) first
    bool left = false;         // (H109) another object's picture at its quad's left (a car's name logo, as NFS's logo textures
                               // sit at the left of their box), not centred
    std::uint32_t fill[2] = {};  // (2026-12-17) no file but flat colours, 0xFFRRGGBB: a 16 x 16 colour swatch over the whole quad (the disc's striped
                                 // swatches' shape: [0] the top left half, [1] the bottom right, split corner to corner); 0: not one
    bool operator==(const ObjectPicture &) const = default;
};
void set_object_pictures(std::map<std::string, ObjectPicture> pictures);
// (H116) a picture for any bitmap object whose texture is `texture_hash` (FlailerBitmapChunk::TextureHash +0x50, a texture
// the front end's pack need not have: a new track's name logo, new_tracks.cpp); kept until set again (no 0.2 s rule).
// stand_in_hash: a texture the pack has whose TextureInfo (its size, S / T) the object uses meanwhile (the base's logo)
void set_texture_picture(std::uint32_t texture_hash, ObjectPicture picture, std::uint32_t stand_in_hash);
// (H109) the 4-way car select: a picture on one player's object only (key as above; looked up first, for an element of that
// player's screen, hud4::player_of); an empty file clears it. Set every frame, as the above
void set_player_picture(int player, const std::string &key, ObjectPicture picture);
// (H109) the 4-way car select: one player's carousel badges (the whole map, as set_object_pictures; looked up after its
// set_player_picture ones, for an element of that player's screen; a CLOAK tile without one there shows its own texture)
void set_player_object_pictures(int player, std::map<std::string, ObjectPicture> pictures);
// (H103) the championship tree's pieces (its leaves, bars, indicator) drawn between tree_begin() and tree_end() are all placed
// as the 4:3 picture centred on the screen (one unit), not by rows (off-centre leaves came apart / stretched at 16:9)
// (H104) the game only queues a bitmap's / text's polys (FlailerRenderManager::AddFlailerStrip) and draws them later
// (RenderLayer -> FlailerStrip::Render, after the tree's code returned): the strips queued inside are tagged and get the
// tree's placement when drawn. s1_begin / s1_end: S1's leaf (unlocked) - its strips drawn with strip_s1() true (compose.cpp:
// its green panel blue)
void tree_begin();
void tree_end();
void s1_begin(bool yellow = false);  // (H104) a blue (S1's kind) or a yellow new event's leaf
void s1_end(bool yellow = false);
bool strip_s1();
bool strip_yellow();
TextureRef object_picture(const char *name, bool *grow = nullptr, bool *left = nullptr, bool *fill = nullptr);  // nullptr: none for that object; *grow: ObjectPicture::grow
// (*fill: a flat swatch, drawn with the quad's own S / T, not fitted)
// the quad's S / T (Q 1) for it, the quad grown to NFS's car tile shape (kTileAspect); pixel_aspect: a GS pixel's width / height on the screen
// tile: a THUMBNAIL_* tile (grown to NFS's car tile, filled); else fitted, its shape kept
void fit_picture(GpuDraw::PolyVertex *v, int count, const TextureRef &picture, float pixel_aspect, bool tile, bool grow, bool left = false);

}  // namespace native::hud_layout
