// Gran Turismo 3's body for car 67 "Porsche 911 GT3" (gt3_body.cpp).
#pragma once

#include "model_job.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace native::gt3_body {

// queue_model (compose.cpp), after the job's strips and mesh: the player's car 67's 911 Turbo body becomes the GT3 body
// (its mesh and strips), the 911's parts the GT3 body has are not drawn; (H79 0b) in the front end a 3D car of type 67
// (model: the eModel drawn, found in its CarRenderInfo). True when it changed the job.
bool substitute(ModelJob &job, std::uint32_t solid, const Mat &matrix, std::uint32_t model);
// (H160) the game's SKRATCHES texture, for the scuffs of a damaged car
void set_scratches(TextureRef t);
TextureRef scratches();  // (any thread) EA's SKRATCHES as last found (null: not loaded): kShader's scuffed() takes its pixels
// (H160) the game is about to dent this solid (a car body): its shape as it is now kept, for fitting the GT bodies
void before_damage(std::uint32_t solid);
// (H160) the car being drawn has its headlights off at this time of day (the car viewer's Lights tab): no beams
bool head_lights_dark();
bool tail_lights_own();  // and its tail lights on by themselves by that tab's file
// (the same car) his fog ('F') / semi ('S') headlights: the share of a headlight's light now, 0 off; -1: not such a light (the flare's Name, +0x10). A fog light's angle out
float extra_light(char kind);
float fog_light_out();
// the car being drawn: its tail lamps dim (lights on, not braking): the texture it wears and the lit one, by NameHash; false: not now
bool tail_dim(std::uint32_t model, std::uint32_t *unlit, std::uint32_t *lit);
float tail_dim_level();
// the type of the car a model draw belongs to (a race: any car of the world; the front end: its 3D cars); -1: none
std::int32_t car_type_of(std::uint32_t model);
// (H81, the lead's idea) the colour of a GT3 paint as the body shows it: the median (by brightness) of the paint's own texels
// (those that differ between paints), 0xBBGGRR in display bytes; false when the body file is not there
bool paint_colour(int paint, std::uint32_t *rgb);                           // car 67 (as before)
bool paint_colour(std::int32_t car_type, int paint, std::uint32_t *rgb);  // (H86) any GT car with 2+ paints
void frame();
double bodies_mb();  // (H153) the GT bodies read and kept, decoded MB (the memory log)
// (H92) the GT4 rim a GT car wears by default ("<code>w", g_cars[].rim; "" BBS / none); nullptr: not a GT car
// (the backfire) a GT car's own exhaust ends in the car's frame (x forward, y left, z up): position, direction; false: not (yet) known
bool tail_end(std::int32_t car_type, float &x);  // where its GT body ends, the car's own x (forward); false: no GT body (yet)
bool exhausts(std::int32_t car_type, std::vector<std::array<float, 6>> &out);
const char *default_rim(std::int32_t car_type);
// (H95) the GT cars round the car select's cursor (the current first): their bodies read ahead on a loader thread
void prefetch(const std::vector<std::int32_t> &near);
// (H95 d) GT4 rims by id ("bbs_002w"): read ahead on the loader thread (Select Rims: the rims round the list's cursor)
void prefetch_rims(const std::vector<std::string> &ids);  // at eDisplayFrame (render_hooks.cpp): car 67 at full detail at any distance

}
