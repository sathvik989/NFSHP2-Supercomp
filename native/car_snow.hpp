// The snow the lead paints on a car by hand (the car viewer's Snow tab, 2026-12-17: "I want to hand edit the snow"): a grid of weights round the body,
// exports/<code>/<code>_SNOW.bin for ours, exports/vanilla_snow/nfs_<CAR>_SNOW.bin for the game's (scripts/gt_viewer.py save_snow). A car with one wears it in
// place of the shader's own coat (gpu_renderer.cpp car_snow). A car he has not painted wears the automatic snow, exports/auto_snow/<code>_SNOW.bin (scripts/car_snow_auto.py:
// that coat and his nose snow; "even my strokes are supposed to be automatic"); without either nothing changes. Drawing only.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace native {
struct SolidMesh;
}

namespace native::car_snow {

constexpr std::uint32_t kAcross[3] = {128, 56, 40};  // the grid: along the car, across, up
constexpr std::uint32_t kCells = kAcross[0] * kAcross[1] * kAcross[2], kHead = 8;  // (kHead words: the model's metres -> the grid, 3 scales, 3 offsets)
constexpr std::uint32_t kSlotWords = kHead + kCells / 4, kSlots = 20;

// our car's mesh key (SolidMesh::snow_key); the game's cars go by their body solid's name hash
constexpr std::uint32_t our_key(int type) { return 0x53000000u | static_cast<std::uint32_t>(type); }
// the game thread, every frame: the files looked at twice a second while it snows. ours: each of our cars loaded, with its body's fit - the model's metres x scale + offset
// = the file's metres (forward, left, up)
struct Ours {
    int type;
    std::string path, automatic;  // his file, the automatic one
    std::array<float, 3> scale, offset;
};
bool look_now();  // (it snows and it is time: the caller makes the list)
void look(const std::string &vanilla_folder, const std::string &auto_folder, const std::vector<Ours> &ours);
// any thread: the car's place in the buffer + 1, 0: none painted (or not on the graphics chip yet)
int slot(const SolidMesh &mesh);
// the render thread: what changed, to be written at (slot x kSlotWords) words
struct Upload {
    std::uint32_t slot;
    std::vector<std::uint32_t> words;
};
bool next_upload(Upload &out);

}  // namespace native::car_snow
