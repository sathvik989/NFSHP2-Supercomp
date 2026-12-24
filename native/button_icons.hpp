// The button icons (the lead, 2026-12-24: Kenney's Input Prompts in place of the game's PS2 button pictures, following the
// device last touched - the DualSense white filled, the Xbox pad coloured outline, the keyboard white outline with the key
// the layout in force has on that button). The game draws every button glyph from one font picture, GLOBALB's BUTTONSOUT
// (128 x 256): the renderer's upload (gpu_renderer.cpp build_texture) asks here and gets that picture 8 times as large, each
// known glyph's box filled with its icon (trimmed to what it shows and fitted to the box, its shape kept), the rest - the
// racing wheel, the game's own glyphs we have no icon for - the game's, enlarged. The icons: resources/button_icons (256 px,
// scripts/render_button_icons.py). NFS_BUTTON_ICONS=0: the game's pictures.
#pragma once

#include <cstdint>

#include "panel_skins.hpp"
#include "texture_decode.hpp"

namespace native::button_icons {

constexpr std::uint32_t kButtonsOut = 0xB85DE386u;  // BUTTONSOUT's name hash

// (2026-12-24, the lead: "the controller logo doesnt change to keyboard logo in the keybinds menu") the Controller pages' pad
// pictures (FRONTB's CONTROLLER10..34: one per layout; the wheels' 40 / 50 / 51 stay the game's) become the device's: Kenney's
// DualSense / Xbox silhouette or our keyboard (resources/button_icons/pictures)
bool swapped(std::uint32_t name_hash);  // BUTTONSOUT or one of those pictures

// the keyboard's keys of the race layout: while driving, and on the Controller pages' configuration screens (their list is
// the race's controls)
bool race_keys();

// (the lead: "why is hint E anyways? I made it H right?") a text chunk about to be drawn: the configuration screens' Help hint
// (the BUTTONSOUT text "k" at the bottom) gets the menus' Help glyph (the picture's free strip) for this draw - the font's
// glyph for 'k' pointed at ours, given back by help_glyph_end. Modern mode only (our glyph lies in the reserve).
// (the lead: "why is the W and S moved down a little?") the same draw lines up the screen's second Throttle / Brake button
// with the first (the game's layout has them 2 lower: y 115 / 148 against 113 / 146, unseen with the PS2's two shapes)
struct HelpSwap {
    std::uint32_t slot = 0, old = 0;
    std::uint32_t moved = 0, old_y = 0;
    bool any() const { return slot || moved; }
};
HelpSwap help_glyph(std::uint32_t chunk);
void help_glyph_end(const HelpSwap &swap);

// what the picture depends on now (the device, its keys): prepare_texture makes BUTTONSOUT again when it changes. 0: off.
std::uint32_t variant();

// BUTTONSOUT's picture with the icons, or none (another texture, off, no icons found). Any thread.
panel_skins::SwapRef find(const DecodedTexture &image);

}
