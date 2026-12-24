// H49: the handling-mode label beside the rear-view mirror (Modern mode only).
#pragma once

#include <webgpu/webgpu.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace native::hud_label {

// After the display read-out into `picture` (DisplayParams dp: dbx, dby, -, halved, width, height, first word, samples per
// GS pixel down | across << 16): "Classic" / "Extreme" / "Debug" drawn into the picture right of the mirror. Nothing
// outside Modern mode or outside a race.
// (H83) short texts drawn in the game's font over the front end, each centred on (x, y) in GS frame pixels, `height` GS
// pixels tall (customize.cpp: S / M / L on the rim size swatches); drawn while set again at least every 0.2 s
struct Mark {
    float x = 0, y = 0, height = 10;
    char text[4] = {};
};
inline constexpr int kMaxMarks = 4;
void set_marks(const std::vector<Mark> &marks);
// (2026-11-10) a picture drawn over the front end in the rectangle x, y, w, h (GS frame pixels), its aspect kept, at its left,
// centred in height; `file`: a raw picture (scripts/png_to_rgba.py: "RGBA", u16 w, u16 h, RGBA8), loaded once. Drawn while set again
// at least every 0.2 s (new_cars.cpp: a GT car's own name logo in the car select's car logo place)
void set_picture(const std::string &file, float x, float y, float w, float h);

// The track editor's overlay (track_editor.cpp, TRACK_EDITOR_PLAN.md): a crosshair in the middle, a hotbar of tools along the
// bottom (the chosen one lit), a line about the picked piece above it and a help line at the top. Drawn while set again at
// least every 0.2 s.
struct Editor {
    std::vector<std::string> tools;
    int tool = 0;
    std::string info, help;
    bool cross = false;  // (H159) the crosshair without the tools (the studio's: studio_cam.cpp)
    bool aimed = false;  // the crosshair on a piece (drawn yellow, else white)
    std::vector<std::array<float, 4>> lines;  // the picked piece's box outline: x0, y0, x1, y1 in frame GS pixels (as Mark)
    // the item picker (a panel on the left): its title (the category), the rows shown, the lit one, a count line
    bool picker = false;
    std::string picker_title, picker_count;
    std::vector<std::string> picker_rows;
    int picker_lit = -1;
};
void set_editor(const Editor &e);

// The handling panel (tuning_panel.cpp): a box in the middle of the picture over the pause menu, its title, a row per
// value (the lit one on yellow), a help line under it. Drawn while set again at least every 0.2 s.
struct Panel {
    std::string title, help, help2;
    std::vector<std::string> rows, values;  // each row's name (left) and value (in a column on the right)
    int lit = -1;
    float scale = 1.0f;  // the whole panel's size (LAN play's panels: 1.5)
};
void set_panel(const Panel &p);

// LAN play's name tags (hud4.cpp lan_tags): lines of text in the game's font, each centred on (x, y) in GS frame pixels (as Mark), `height` GS pixels
// tall. Drawn while set again at least every 0.2 s.
struct Tag {
    float x = 0, y = 0, height = 8;
    std::string text;
    std::uint32_t colour = 0;  // (the LAN lobby's names) 0x00BBGGRR the letters are tinted with; 0: the font's own white
    bool centre = true;        // false: x, y its top left
};
inline constexpr int kMaxTags = 16;
void set_tags(const std::vector<Tag> &tags);

void encode(WGPUDevice device, WGPUQueue queue, WGPUCommandEncoder enc, WGPUBuffer picture, const std::uint32_t *dp);

}  // namespace native::hud_label
