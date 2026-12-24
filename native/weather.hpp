// H142: rain and snow back (Modern mode only; NFS_WEATHER=snow|rain). The alpha (A0.98) drew them, the beta and release
// cut the drawing: ALPHA.md section 5 has what its UpdateStorm (0x10E6D8) / RenderStorm (0x10EC68) do, read from its
// machine code. This is that routine natively: the same particles round each player view's camera (the alpha's settings
// blocks RainStorm 0x2624E0 / SnowStorm 0x262530: fall, drift, lifetimes, colours), stepped by time (the alpha: per
// frame at 60), drawn as world quads by compose.cpp where the alpha wrote 1-pixel GS lines over the picture.
// Drawing only: no game code is called (the alpha's ground test, TopologyCoordinate::GetElevation, is NOT - it fills
// the track polygon cache the simulation reads, NATIVE_RENDER_COUPLING.md; the scene's depth hides what falls below
// the road instead). The one thing written is the game's own fog override (game_tick), read by the drawing's fog
// (eView::GetWeatherQuery) and the sound scape only.
#pragma once

#include "gpu_renderer.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace native::weather {

// a storm is on (Modern mode and NFS_WEATHER=snow|rain)
bool on();
// compose.cpp, with the night mode's tick: snow's fog (the lead, 2026-12-11: "use the foggiest setting for fog and double
// it while you are doing the snow mode") through the game's own knobs - WeatherUseTweakerValues 1 makes WeatherManQuery
// answer WeatherFog / WeatherFogStart / WeatherFogColourR/G/B for every view instead of the track's fog regions.
void game_tick();
// compose.cpp, where the night mode grades the picture: snow's winter light (the lead, 2026-12-11: "the sun's temperature
// needs to be adjusted for winter, the world needs to look cooler") - r g b multipliers for the lights' directional
// colours, their ambient and the prelit world. False: no grade. (NFS_WINTER_LIGHT / _AMBIENT / _WORLD: "r,g,b")
bool grade(std::array<float, 3> &light, std::array<float, 3> &ambient, std::array<float, 3> &world);
// compose.cpp, a world texture by its TextureInfo.DebugName: how snow lies on it (the lead, 2026-12-11: "a snow layer to
// the road shoulders, tint the road and trees and grass"; National Forest first). 0: as it is.
enum Surface : int { kNone = 0, kGround = 1, kShoulder = 2, kFoliage = 3, kRoad = 4, kDusted = 5, kRock = 6, kShadow = 7, kLane = 8, kMedian = 9, kSign = 10, kWetLane = 11, kWetGround = 12, kTyre = 13, kTyreSide = 14, kCarBody = 15, kWiper = 16, kWall = 17, kSideRoad = 18, kFrost = 19, kPowder = 20, kSignTurned = 21 /* (a sign whose picture stands on its head: the cap at the texture's bottom) */ };
int surface(const char *name);
// a world model's texture in Alpine's mine (x, y: the model's middle): no snow on it, outdoors it has
bool in_the_mine(const char *texture, float x, float y);
// True: this surface's snow lies by the way a face points (the lead, 2026-12-11: "snow falls from top to bottom not at the
// sun's angle") - the shaders put it on what faces up (strip flag 0x1000000, gpu_renderer.cpp snow_texel), the texture is
// left as it is. False: baked into the texture (cover).
// (kWall: a building's or a beam's - both: by slope what lies on top, and a light frost in the texture for its upright faces)
inline bool by_slope(int surface) { return surface == kGround || surface == kRock || surface == kDusted || surface == kWall; }
inline bool baked_too(int surface) { return surface == kWall; }
// what the cars throw up, by its particle texture (the lead, 2026-12-16: "any particles that the car kicks up when driving on dirt / snow natively needs to be
// given the snow treatment ... Exclude the water effect", "All leaves, frosted"): kFrost leaves, mulch and grass, kPowder dust, sand, gravel and clods, 0 the others
int particle(const char *texture);
// a particle's colour with snow on: the brown of dust and dirt made snow's (a grey or blue one - tyre smoke, water - stays)
void particle_colour(std::uint8_t &r, std::uint8_t &g, std::uint8_t &b);
// True: a car's painted skin (the lead, 2026-12-11: "for the car body we could add a little snow layer too, more on the back
// due to the snow being kicked up by the car itself ... a texture coat") - a coat laid by the shaders over the body's own
// strips (strip flag 0x20000000, gpu_renderer.cpp snow_texel): on what faces up, and spattered over the back. The
// texture is left as it is. (The game's own coat over a body is its damage scuffs: one more model, <CAR>_SCUFFS, a shell
// over the body drawn unlit when BodyDamage::GetVisibleTotalDamage passes a limit - CarRenderInfo::Render; not every car
// drawn has one (the add-on cars), so the coat is the shaders'.)
inline bool car_body(int surface) { return surface == kCarBody; }
// gpu_renderer.cpp prepare_texture_snow: a texture's image (rgba, 4 bytes a texel, row 0 its top) with snow on it as `surface` says
void cover(int surface, std::uint8_t *rgba, int width, int height);
// compose.cpp queue_model, a car's tyre model drawn (a solid named ..._TIRE_...): where its wheel is in the world. Snow
// thrown up behind the wheels (the lead, 2026-12-11: "the snow being thrown up by the tyres") comes from these: the
// pictures' own positions, nothing of the game's state read or written. Drawn with the flakes (quads).
void wheel(const float position[3]);
// compose.cpp, once per view per displayed frame (the game thread): the view's particles stepped to now and added to
// `out` as quads in world space, 4 vertices each in triangle-strip order (GpuDraw::poly_world). view: the eView;
// world_view: its WorldViewMatrix (rows, row-vector convention); fov_degrees: the view's field of view.
void quads(std::uint32_t view, const std::array<float, 16> &world_view, float fov_degrees, std::vector<GpuDraw::PolyVertex> &out);

}  // namespace native::weather
