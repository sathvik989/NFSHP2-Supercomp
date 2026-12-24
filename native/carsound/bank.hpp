#pragma once

// (H109) the game's car sound data, read by the port itself from the disc (NFSHP2/ZDIR.BIN + ZZDATA.BIN, as the game's
// bFile finds them: bStringHash of the path):
//   - a car's engine bank, SOUND\<CarTypeInfo Sound.BaseName>.MSH / .MSB (NewEBMW, NewE993 ... 18 of them). MSH: u32 size
//     0x2C0, u32 0x10, u32 patch count, then 52-byte patches: name[32] (Sound.Prefix + the sample's suffix), u8, u8, u16
//     Hz (22050), u16 volume (0x1FFF; the horn 0x3FFF), u16 0x3FFF, u32 offset into the MSB, 8 zero. MSB: SPU ADPCM, each
//     sample a silent first frame, its loop from frame 1 to the end frame.
//   - the engine's volume curves, SOUND\ENGINE.CTB (coast) / ENGINE.LTB (load): 8 slots, patchnum[8] (signed) at 0x20, the
//     slot's curve at (0x128 + 4 i) + the u32 there: one byte per engine level 0..440.

#include "mixer.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace native::carsound {

inline constexpr int kEngineSamples = 12;  // PlayerEngineSound's, in its order (kSuffix)
inline constexpr int kLevels = 441;        // engine levels 0..440

struct Sample {
    std::vector<float> pcm;
    std::size_t loop = 0;
    float rate = 22050;  // Hz at pitch 0
    float volume = 1;    // the patch's, 0x3FFF = 1
    bool loops = true;   // (native audio S2b) its last block repeats (else: played once)
    bool ok() const { return pcm.size() > 1; }
    mixer::Sound sound() const { return {pcm.data(), pcm.size(), loop}; }
};

struct Bank {
    std::array<Sample, kEngineSamples> engine;
    bool ok = false;
};

struct Curves {
    std::int8_t patch[2][8] = {};                      // [0] coast (CTB), [1] load (LTB): the engine sample, -1 none
    std::uint8_t volume[2][8][kLevels] = {};
    bool ok = false;
};

// the car's engine bank (its Sound.BaseName / Prefix), loaded the first time (game thread); null when it is not there
const Bank *engine_bank(const std::string &base_name, const std::string &prefix);
const Curves *engine_curves();
// (native audio S2b) one patch of a bank on the disc by name (SOUND\<bank>.MSH / .MSB, the name compared without case),
// decoded once and kept for the run; null when it is not there
const Sample *bank_patch(const std::string &bank, const std::string &name);
// (native audio S2a) a file of the game's archive by its path (e.g. SOUND\\InGame.MSB), read from the disc; nullopt when absent
std::optional<std::vector<std::uint8_t>> read_game_file(const std::string &path);

}  // namespace native::carsound
