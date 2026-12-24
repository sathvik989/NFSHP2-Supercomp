// H74 / H76: new cars in Modern mode (new_cars.cpp): types 64 (the 360 Spider), 65 (BMW M5), 66 (BMW Z8) NFS Editions.
#pragma once

#include <string>
#include <vector>

#include "ps2/cpu.hpp"

#include <cstdint>
#include <string>

namespace native::new_cars {

// (2026-11-26) the car select's list in its order, with the cars' full names: recorded each time the car select builds its
// list (a normal race, not Be a Cop or an event) and kept in a file beside the memory card (<card>.carorder) for a session
// that starts without the car select; empty when neither has been seen. car_changer.cpp offers it in a race
struct CarChoice {
    std::int32_t type;
    std::string name;
};
const std::vector<CarChoice> &car_select_order();

// our language ids for the new cars' full / short names (not the game's; two per car from here), answered through text()
inline constexpr std::uint32_t kFirstText = 0x7F0D0101u;

void race_hud_swatches();  // Player::RenderHud, the whole (hud4.cpp's hook): our paints' swatches in the skin rows for the live split list
bool render_hud(ps2::Cpu &c);  // Player::RenderHud: a new car's tach on its dial's scale (track_editor.cpp's hook calls it)
void fix_race_skins();  // after the game set up a race's drivers: ours with a skin they lack get their default paint
bool is_new_car(std::int32_t car_type);                // a type past the game's 64 (Modern, the new cars on)
std::uint32_t text(ps2::Cpu &c, std::uint32_t id);     // the string for one of our ids (0: not ours)
bool racing_new_car(std::uint32_t racing_car);         // a RacingCar driving a new car type (no high score for it)
int gt3_paint(std::int32_t car_type);                 // H79: the car's own paint for its chosen skin (car 67: GT3's), -1 none
int paint_for_skin(std::int32_t car_type, std::uint32_t skin);  // H79 0b: the car's own paint for one of its skins, -1 none
// (H92) a new car's own maker badge (the carousel's: its full name's first word): a GT4 badge file (exports/gt4/badges), or
// an NFS maker's carousel object (THUMBNAIL_<car>); false: not a new car with its own maker badge
bool maker_badge(std::int32_t car_type, std::string *file, std::string *nfs_object);
// (H92) a new car's own name logo file (exports/<name_logo>), "" none
std::string name_logo(std::int32_t car_type);
// (H92) a new car's carousel tile exactly as the car select draws it: its GT4 badge file and class frame colour (0xFFRRGGBB),
// or an NFS maker's carousel object; false: not a new car with a badge of its own
bool carousel_picture(std::int32_t car_type, std::string *file, std::uint32_t *border, std::string *nfs_object);
// (H107) a car select tile's frame colour (0xRRGGBB, the 7 classes' borders) for the layout object being drawn: the game's
// cars' THUMBNAIL_<CarTypeName>, our cars' THUMBNAIL_CLOAK_<n> (the car on it now); 0: none / not a car tile
std::uint32_t tile_border(const char *object);
struct KeptAs {
    std::int32_t type, model, skin;  // our car, and the car and skin the game's save holds in its place
};
std::vector<KeptAs> kept_as();  // (H161: save_cars.cpp)

// LAN play's lobby (lan_menu.cpp): the cars a player can take - every car type with a class (car_classes.hpp: no cops, no traffic), its CarTypeName and its
// class's index (0 E .. 6 A); how many were written (at most max). Nothing before the car tables are made (the front end loaded).
struct LanCar {
    int type = 0, cls = -1;
    char name[33] = {};
};
int lan_cars(LanCar *out, int max);
// the names as the game shows them, read once (game calls: from a hook on the game's thread); false: the car tables are not made yet
bool lan_names(ps2::Cpu &c);
// the car type the front end's ride (RideInfoByGameMode: Type, SkinNumber) stands for: one of ours is kept there as its model car with a skin (build_ride_info)
int lan_ride_type(std::int32_t type, std::uint8_t skin);
int lan_skin(std::int32_t type);  // the chosen skin of one of our cars, -1 not ours

}  // namespace native::new_cars
