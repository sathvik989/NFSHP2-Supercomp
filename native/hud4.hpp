#pragma once

// H109 phase 5 (SPLIT_SCREEN_PLAN.md): the four players' HUDs while 3-4 players race (hud4.cpp).

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::hud4 {

// each frame from views4's layout (eDisplayFrame, the game thread): players 3 / 4's HUD screens made / kept, the map of
// HUD objects to players; split: 3-4 players are racing on their views
void frame(ps2::Cpu &c, bool split);
// the player (0..3) whose HUD the flailer object `chunk` belongs to while 3-4 players race, else -1
int player_of(std::uint32_t chunk);
// the 4-way car select: the object is one of a player's popups' (HANDLING / READY), not its screen's
bool popup_object(std::uint32_t chunk);
// that player's HUD element moved into its view: x shift by the element's anchoring (0 left, 1 centre, 2 right, 3 full
// width) on a screen `width` GS pixels wide, y shift (GS pixels); a full-width element is scaled across by *sx (about the
// screen's left edge) before its shift
void shift(int player, int anchoring, int width, float *dx, float *dy, float *sx);
// LAN play, own views: that player's HUD element (GS rows y0 .. y1) over the whole screen on its own machine, off the picture on the others; false: not such a race
bool own_view(int player, float y0, float y1, float *dy);
// a HUD element's GS rows [y0, y1] lie wholly off the screen (its screen hides it there: not moved into a view)
bool off_screen(float y0, float y1);
// the 4-way car select's screens are placed (fitted whole into the quarters, hud_layout.cpp), not a race's HUDs
bool fitting();
// (H109) the 4-way car select's player (0..3) whose screen has that hash; -1 none / not fitting
int player_of_screen(std::uint32_t hash);
// player's quarter (column 0 / 1, -1: the whole width, player 3 of 3; row 0 / 1) and the half its screen is laid out for
// (0 top, 1 bottom); the screen's height (GS pixels)
void quarter(int player, int *column, int *row, int *source_row, int *height);
// 3-4 players' HUDs are being placed (hud_layout opens its elements for them at 4:3 too)
bool on();
// as on(), and while two players race with player 2 a cop (only its HUD screen is ours: a copy of the top one, moved down)
bool placing();
// inside a player's Player::RenderTrackMap while 3-4 players race: its 2D quad's GS vertices (x, y at xy[k * stride],
// n of them, on a target sw x sh) moved into the player's view; false (unchanged) otherwise
bool map_quad(float *xy, int n, int stride, int sw, int sh);
// Player::RenderHud / RenderTrackMap for 3-4 players (track_editor.cpp's hooks call them): true when handled
bool player_hud(ps2::Cpu &c);
bool player_map(ps2::Cpu &c);
// at each race's InitCars (players.cpp before_init_cars): players 1..4's text colours on the race's start / end screens
// (players.hpp kTextColours) switched on in Modern (any number of players), off otherwise (the game's PlayerTextColors)
void text_colours(bool on);

}  // namespace native::hud4
