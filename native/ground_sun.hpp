#pragma once
// (H157) the baked shadows: how much of the sun each texel of the ground along the road sees, worked out on the PC (scripts/bake/shadow.py) and
// looked up by the ground's world x, y. Drawing only; Modern mode, a track with a file (bakes/shadows/route<N>.shadow.bin) and a colour bake.
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace native::ground_sun {

constexpr std::uint32_t kPage = 128, kAcross = 64, kLevels = 3;  // a page's side in texels, pages a row of the picture, its smaller copies
constexpr std::size_t kHead = 16;                                // the table's first floats (gpu_renderer.cpp kGround)

struct File {
    std::uint32_t route = 0, across = 0, rows = 0, pages = 0;
    float texel = 0, corner[2]{}, sun[3]{}, shade[3]{};
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> strips;  // model's name hash -> its strips that are ground
    std::vector<std::array<float, 5>> cells;   // two levels of (page, -1 none, -2 one value; its mean), the height between them
    std::vector<std::uint8_t> picture;         // the pages one after another (let go once they are on the graphics chip)
    std::vector<std::uint8_t> small;           // each page at 16 x 16, kept: the game thread's own look
};
struct Place { float x, y, radius; };

// is there anything to draw with (decided once, from NFS_BAKE_DIR): the shaders' extra bindings exist only then
bool possible();
std::uint32_t picture_rows();  // rows of pages the largest track's file needs

// the game thread (color_bake::tick): the track, how strong (0: off), where EA's own shadows stay
void choose(std::uint32_t route, float strength, std::vector<Place> eas);

void show(bool ours);  // (Select: EA's / ours)

// what is on now; version changes with every change of it
struct State { std::shared_ptr<const File> file; float strength = 0; std::vector<Place> eas; std::uint32_t version = 0; };
State state();
std::uint32_t version();
bool on();
void picture_done(const File *file);  // the render thread: every page is on the chip
bool ready();

bool ground(std::uint32_t name_hash, std::uint32_t strip);
bool ours_at(float x, float y);         // on, and not one of the places left to EA
bool sun(float out[3]);                 // the raised sun's place
float share(float x, float y, float z);  // of the sun on the ground there (1: all of it)

void car_at(const float p[3]);               // the car whose shadow the game draws next (sh_Setup)
float car_shadow(float x, float y, float z);  // how much of the game's own shadow stays at a corner of it

}  // namespace native::ground_sun
