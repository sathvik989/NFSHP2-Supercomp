#pragma once

// The game's own scrolling menu list on a game screen that has more rows than places (H164; the lead, 2026-12-23: "I think scrolling is the
// neatest and goes with the game", "if we do the scrolling part here then later on we can use the idea to implement elsewhere"). First user:
// the Player Names screen (player_names.cpp); meant next: the LAN host's page, the custom event maker.
//
// The game's part (FRONTEND.md "The scrolling list"): tScrollingMenuList (0x38; the Audio and Display pages and the race setup screen have one).
// It holds a list of the screen's objects (each with a y animation of half a second); a MENUITEM_HIGHLIGHT of an item above its top place or
// below its bottom place moves ALL its objects by the same step so the item comes to that place; every object is clipped to a hidden picture
// of the screen (the clip region), and two arrows (up / down, pulsing) say that rows lie beyond. This module makes that list on any screen:
// the arrows and the clip region are copied from the Audio page when the screen has none.
//
// Use (a screen's code; `slot` 0 .. 7 names the list, one a screen - take a free number, the list below):
//   1. the rows: the screen's FlailerMenu takes its items MENUITEM_1 .. MENUITEM_16 in number order, wherever they stand; rows the screen
//      lacks are copies of its own (a text object copied into guest memory of ours and linked into the screen's list BEFORE FlailerMenu's
//      constructor looks: a menu_ctor in track_editor_menu.cpp's chain), placed below the others at the rows' step, also below the panel.
//   2. when the screen opens (its SCREEN_ACTIVATE, or its first message):
//          native::scroll_list::Setup s;
//          s.screen = <the screen's hash>;  s.rows = {MENUITEM_1, ...};          // the items, top to bottom
//          s.with = {<every other object that moves with the rows: values, labels>};
//          s.clipped = {<objects placed by other code that must not show outside: the left / right arrows>};
//          s.top = MENUITEM_1;  s.bottom = <the item standing in the lowest place now>;
//          s.look = {<where the arrows and the clip region go, in the screen's 640 x 448 units>};
//          native::scroll_list::open(c, slot, s);
//   3. every message of the screen, before the screen's own handling (as the game's screens do): native::scroll_list::event(c, slot, msg, data);
//   4. when the screen is left (its SCREEN_UNACTIVATE, or the next screen's menu_ctor): native::scroll_list::close(c, slot) - the objects go
//      back to where they stood. Not later than the front end's unloading: the list holds pointers to the screen's objects.
// Extras: window() another lowest place and clip height for a while (a panel over the list's lower part: the name keyboard), show() an
// item brought into the places now, shift() one object moved at once to another row (no animation), aim() where an object is headed.
// Looks changed in a running game (the lead, 2026-12-23: no build for a number): NFS_SCROLL_FILE=<a text file> holds `key value` lines (# starts
// a comment; a number, 0x.. for a hash, or words to the line's end); tune() / tune_text() answer a key's value or the compiled default when
// the file or the key is missing, tune_changed() says once that the file was written again (looked at once a second) - the screen then closes
// its list, places its objects by the new values and opens it again (player_names.cpp relayout). The keys are the screen's own ("names.row_step");
// the list's: scroll.source_screen, scroll.clip_region, scroll.up_arrow, scroll.down_arrow (the hashes the three objects are copied from: read when
// they are copied, once a game) and scroll.arrow_layer (their Z). Final values go back into the code as the defaults; the file stays an option.
// NFS_SCROLL_LOG=1 says what it does. Slots in use: 0 the Player Names screen.

#include "ps2/cpu.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace native::scroll_list {

inline constexpr int kSlots = 8;
// the names the game's screens give these objects (bStringHash): the list's own, also on a screen that got copies
inline constexpr std::uint32_t kUpArrow = 0xEDF2E4EEu, kDownArrow = 0x20D73D01u, kClipRegion = 0xC67CFB4Au;

// where the copied arrows and clip region go (640 x 448 units; the Audio page's own: arrows at x 86 / 90, y 77 / 301, the region 20, 73,
// 690 x 260). Not used for objects the screen has itself.
struct Look {
    float arrow_x = 86.0f, up_y = 77.0f, down_y = 301.0f;
    float clip_x = 20.0f, clip_y = 73.0f, clip_w = 690.0f, clip_h = 260.0f;
};
struct Setup {
    std::uint32_t screen = 0;            // the screen's hash
    std::vector<std::uint32_t> rows;     // the menu's items, top to bottom (object hashes): they scroll, and they alone decide the arrows
    std::vector<std::uint32_t> with;     // the other objects that scroll with them
    std::vector<std::uint32_t> clipped;  // clipped to the region only (not moved by the list)
    std::uint32_t top = 0, bottom = 0;   // the items standing in the highest and the lowest place when opened
    Look look;
};

// The list made (the game's constructor, AddObject for every row and object; the arrows hidden until rows lie beyond). False: the screen is
// not loaded. A list left open in the slot (its screen never said it closed) is forgotten, not freed: its objects may be gone.
bool open(ps2::Cpu &c, int slot, const Setup &setup);
bool is_open(int slot);
// The game's tScrollingMenuList::HandleEvent (MENUITEM_HIGHLIGHT 4: scroll to the item; SCREEN_TICK 18: the animation), then the arrows
// shown by the rows alone (the game's own rule counts every object: a value text a pixel lower than its row keeps the down arrow lit).
void event(ps2::Cpu &c, int slot, std::uint32_t msg, std::uint32_t data);
// The list's destructor: every object back at the y it had when opened, the arrows hidden.
void close(ps2::Cpu &c, int slot);
// The lowest place at `bottom_y` and the clip region ending at `clip_bottom` from now on (both in the screen's units); 0: as opened.
void window(ps2::Cpu &c, int slot, float bottom_y, float clip_bottom);
// The item brought into the places (the game's SetCurrentObject), the arrows set.
void show(ps2::Cpu &c, int slot, std::uint32_t item);
// One object of the list `dy` lower at once (its animation's value and aim both); false: not in the list.
bool shift(int slot, std::uint32_t object, float dy);
// Where the list wants the object now (its animation's aim); 0 when it is not in the list.
float aim(int slot, std::uint32_t object);

// The looks file (NFS_SCROLL_FILE): a key's number / words, or the default; whether the file changed since the last call (false without one).
float tune(const char *key, float fallback);
std::string tune_text(const char *key, const std::string &fallback);
bool tune_changed();

}  // namespace native::scroll_list
