#pragma once
#include <cstdint>

namespace ps2 {
// Display-only options, independent of emulated GS state and save states.
// bit 0: edge antialiasing.
// bit 2: sharp enlargement (cubic plus light contrast-adaptive sharpening), the other two bits are not used with it.
// bit 1: soft enlargement (a smooth blend everywhere) instead of the sharp one (hard pixels, only their borders blend).
void set_video_options(std::uint32_t options);
std::uint32_t video_options();
// (NFSHP2 photo mode's Select, the lead 2026-12-25: a before / after for the video) the shown picture as the PS2 showed it: 0 off,
// 1 the whole picture at the PS2's 512 x 448 pixels (each a hard square, no smoothing), 2 its left half so (a thin line between), 3 only that line.
// Display only, as the options above; the blit takes it as its options' bits 3 - 4.
void set_compare_look(std::uint32_t look);
std::uint32_t compare_look();
}
