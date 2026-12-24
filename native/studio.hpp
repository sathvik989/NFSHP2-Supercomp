#pragma once
// (H159) the lighting studio's knobs (STUDIO_DESIGN.md): a track's look, changed live from the workbench's Studio page. Drawing only.
#include <array>

namespace native::studio {

enum class Knob { reflect_strength, reflect_brightness, reflect_contrast, reflect_colour, reflect_paint, reflect_reach, car_bake, head_light, head_spread, head_spread_fade, head_throw, head_throw_fade, head_height, head_on_cars, tail_light, count };
using Values = std::array<float, static_cast<std::size_t>(Knob::count)>;

// the knobs as the renderer uses them (shares: 1 is 100 %; the reach in metres); all at their defaults: today's picture
Values values();
bool changed(const Values &v);  // a knob off its default: the shader's extra steps run (else not one of them, the same picture to the bit)
// the game thread, once a frame: the track's tuning/studio/<track>_<time of day>.txt (else default.txt) read again when saved
void tick();

}  // namespace native::studio
