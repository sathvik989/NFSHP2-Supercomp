#pragma once

// LAN play's menus (lan_menu.cpp, LAN_PLAY_PLAN.md): the LAN Play row of the Hot Pursuit / World Racing menus, the Host / Join / lobby panel, the start of
// the race on every machine and the way back, the pause panel in a LAN race.

#include "lan_lobby_cars.hpp"
#include "hud_label.hpp"

#include "ps2/cpu.hpp"

namespace native::lan_menu {

// from the FlailerMenu constructor's hook (track_editor_menu.cpp): the row put into the two menus' screens before the game builds its menu
void menu_ctor(ps2::Cpu &c);
// once per game frame (the eDisplayFrame hook, in the menus and in a race)
void frame(ps2::Cpu &c);
// the panel is open (the game's pad is kept from it)
bool panel_open();
// the buttons the game still gets while our row is lit / the panel is open (0xFFFF: all). The window's pad goes through ps2::set_pad_capture; the
// headless test pad (menu_live.cpp) asks here
unsigned short game_sees();

// the Hot Pursuit / World Racing menu's callback, at its entry (the LAN Play page); true: handled. ChangeToScreen's next name (nullptr: none)
bool mode_select(ps2::Cpu &c, bool hot_pursuit);
const char *take_swap_screen();
// Host Game was picked and the game's setup / car / track screens are open as the host's options; a row of ours there changed (lan_setup.cpp);
// FrontendDatabase::StartRace's entry (the lobby instead of the race)
bool hosting();
// a LAN game is being set up or is on (host or guest); the host's car class for the game's car select (0 E .. 6 A as new_cars' LanCar; -1: any / no LAN game)
bool in_lan();
int car_class();
void host_option(int row, int value);
// the host's setup screen opens (false: built as one player's) / its Select (true: on to the car select for this device's players)
void host_page(bool select);
bool host_race(ps2::Cpu &c);
// the lobby's race start: true when GenerateJoyEvents' entry became the game's own race start (joysticks.cpp)
bool start_jump(ps2::Cpu &c);
bool lobby_jump(ps2::Cpu &c);
// a LAN race's pause: the game's Pause Menu for this machine's player (the same hook becomes the screen change; the menu's events; its requests)
bool pause_jump(ps2::Cpu &c);
void pause_events(ps2::Cpu &c);
void screen_change(ps2::Cpu &c);  // FlailerScreenList::ChangeToScreen's entry: LAN play's order of the game's screens (track select, car select, the lobby)
std::uint32_t take_laps_ra();  // SelectTrackScreen::StartRace's real return address when start_lap_selector's jump came to it (0: none; track_editor_menu.cpp)
std::uint32_t take_generate_ra();  // GenerateJoyEvents' real return address after pause_jump's screen change came back to its entry (0: none)
bool pause_resume();  // PauseMenu::MaybeResume (players.cpp): true = the Pause Menu is this session's and the resume was asked of it
bool request_unpause(ps2::Cpu &c);  // (back from a race: the same hook becomes the change to the lobby's screen)
// host_race's jump to the lobby's screen: the return address FlailerScreenList::ChangeToScreen's hook puts back (0: none)
std::uint32_t take_jump_ra();
// The lobby on the game's own screen (lan_setup.cpp): a lobby / vote / start is open; its number of rows; the screen shows it now (the test panel
// is then not drawn, its rows are read with shown_now); a button there (what: -1 left, 1 right, 0 Cross) on a row; the lit row; Triangle (true: left)
// setup_built: the setup screen is being built (before lobby_open is asked: Back out of the game's Select Track / Select Car leaves the session);
// screen_gray_row: the row that is shown but not this player's (a joiner's Start Race: grayed the game's way), -1: none
void setup_built();
bool lobby_open();
int screen_rows();
int screen_gray_row();
void on_screen(bool on);
void screen_again(ps2::Cpu &c);  // (the screen built anew: the caller's hook returns true)
const native::hud_label::Panel &shown_now();
std::vector<native::lan_lobby_cars::Car> lobby_cars();  // the lobby's players as their cars (none outside the lobby's own list)
void screen_event(int row, int what);
void screen_lit(int row);
bool screen_back();
}  // namespace native::lan_menu
