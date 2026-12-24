// The police skins we make for cars that have none (scripts/cop_skin.py; the lead 2026-12-12: "make one for any car. Lets
// start with the diablo"). For now only a PREVIEW: NFS_COP_SKIN_PREVIEW=<CAR>:<n> (e.g. DIABLO:6) shows the made skin in
// place of that car's paint <n> (its <CAR>_SKIN<n> and SKIN<n>B pictures, swapped at the renderer's texture upload; the
// game's own texels and everything in the game stay as they are). Modern mode, release. The pictures:
// export/cop_skins/<CAR>_COP_SKIN1.rgba / _SKIN1B.rgba ("COPS", u32 width, u32 height, RGBA8 rows).
#pragma once

#include <string>
#include <cstdint>
#include <memory>
#include <vector>

#include "solid_geometry.hpp"
#include "texture_decode.hpp"

namespace native::cop_skins {

// the texels to upload for this decoded texture: the made skin's colours under the game's own alpha (its gloss) written
// into `scratch`, or nullptr (not the previewed skin: upload the game's). Any thread.
const std::uint8_t *preview(const DecodedTexture &image, std::vector<std::uint8_t> &scratch);

// The words on a police skin (POLICE on the door, the dial 9-1-1 mark on the rear fender) read backwards on the car's
// right side: both sides share one strip of the skin, the right side mirrored. EA's cop models cut a patch round the
// words on the right side and turn its texture coordinates; `cut` does the same to the decoded body of a car we make a
// police skin for (the triangles of its right side split along each patch's rectangle on the skin, the pieces inside
// mirrored in u), on the mesh the renderer draws - the game's model is not touched. A plain paint has nothing in the
// patches, so every paint of the car is drawn through it. `cuts`: this solid (by its name's hash) is such a body
// (prepare_mesh decodes it itself then, not through the Rust crate / the upload thread).
bool cuts(std::uint32_t solid_name_hash);
void cut(SolidMesh &mesh);

// The POLICE CARS we make (the lead 2026-12-12: "its not supposed to be a skin, it will be a seperate cop car"): a car type
// of its own (new_cars.cpp kNew, cop_like) drawn as its model car in the made police skin. `police_car`: the model car's
// name ("DIABLO") when `type` is one, else nullptr. `police_part`: a solid of such a model car (its name starts with the
// car's; asked per solid once). `made`: the made skin standing in for the game's decoded skin picture `game_image` of that
// model car (any of its paints, the big picture or the small B one): our colours under the game's alpha; nullptr when the
// picture is not a skin of the car or the made skin's file is missing.
const char *police_car(std::int32_t type);
// a police car on a GT body (the XJ220, 136): its body file with the painted skin (scripts/gt_cop_atlas.py cop_body, written
// by the livery editor's Save), "" when the type has none
std::string gt_body_file(std::int32_t type);
// such a car's roof bar light `index` (the bar file's markers in their order) in NFS's axes on the body file's car; false:
// none (not such a car, or past the last). `out` may be nullptr (asking only)
bool gt_marker(std::int32_t type, int index, float *out);
bool police_part(const char *solid_name);
std::shared_ptr<const DecodedTexture> made(std::int32_t type, const DecodedTexture &game_image);

// The ROOF BAR of a police car we make (the lead 2026-12-12: "The Lamborghini cop's roof bar, moved onto the Diablo's roof
// (lights flash from it)"; scripts/cop_skin.py bar: export/cop_skins/<CAR>_COP_BAR.bin - the bar's triangles out of
// LAMBOCOP_A lowered onto the car's roof, its two pictures, the six light markers).
// `with_bar`: the car's decoded body with the bar's strips after its own (a mesh of its own, kept per body mesh; the
// body's other draws - the racers' cars of that model - keep theirs); first: the index of the first bar strip; picture:
// each bar strip's picture (0 the lenses, 1 the bulbs and the band); flags, light: each bar strip's eStripEntry.Flags and
// light material (name hash; 0: the default) as the Lamborghini cop's body has them; an empty mesh: no bar (no file).
// `bar_picture`: picture k. `lights`: the six cop light flares (CarRenderInfo::CreateCarLightFlares makes them from a cop
// model's markers; our model car has none) added once to the car's CarRenderInfo `render_info` (its LightFlareList), on the
// game thread; CarRenderInfo::Render flashes them like any cop's (Car.CopLights).
struct RoofBar {
    std::shared_ptr<const SolidMesh> mesh;
    std::size_t first = 0;
    std::vector<int> picture;
    std::vector<std::uint32_t> flags, light;
};
RoofBar with_bar(const std::shared_ptr<const SolidMesh> &body, std::int32_t type);
std::shared_ptr<const DecodedTexture> bar_picture(std::int32_t type, int k);
void lights(std::uint32_t render_info, std::int32_t type);
// AI police: `mixes`: on (Modern mode; NFS_COP_MIX=0 off). `mix_ai_cops`: after FrontendDatabase::SetupCarsForRace, each AI cop
// in the EA police car a car of ours stands beside drives ours or EA's at random (cop_skins.cpp).
bool mixes();
void mix_ai_cops();

}
