#pragma once
// One batch of the sound chip with its voices kept apart (H125 step 7, the multichannel mixer; NATIVE_ENGINE_PLAN.md
// "Surround"): what a mixer outside the chip needs to make the chip's own stereo from it (exactly: the same integer steps)
// and anything else (surround, other rates) later. Plain C layout: a Rust mixer reads it as it is (native/rust_assets
// src/mixer.rs mirrors it field for field).
//
// The chip still runs everything it runs (the voices, the reverb in SPU RAM, the rings the IOP can read): the frame is a
// copy of what it mixed, made in the same batch.
#include <cstdint>

namespace ps2 {

inline constexpr unsigned kFrameSamples = 32;  // the chip's batch (spu2.cpp kBatch)
inline constexpr unsigned kFrameVoices = 48;   // 2 cores x 24

struct FrameVoice {
    std::uint8_t core;     // 0 / 1
    std::uint8_t index;    // 0..23
    std::uint8_t route;    // bit 0 dry left, 1 dry right, 2 reverb left, 3 reverb right (VMIXL / VMIXR / VMIXEL / VMIXER, MMIX)
    std::uint8_t samples;  // how many of the batch it made (a voice that ends stops: the rest are silence)
    std::int32_t out[kFrameSamples];     // after the envelope (sample x ENVX >> 15), before the volume
    std::int32_t vol[kFrameSamples][2];  // the volume left / right the chip used for each sample (fixed, or the sweep's value)
};

struct VoiceFrame {
    std::uint32_t voices;                       // voice[0 .. voices) are the voices that sounded in this batch
    FrameVoice voice[kFrameVoices];
    std::int32_t bed[2][kFrameSamples][2];      // per core, added to its dry sum: the DMA input (x BVOL) + the reverb's return (x EVOL)
    std::int32_t master[2][2];                  // per core, the master volume left / right as the chip multiplies (MVOL)
    std::int32_t extra[kFrameSamples][2];       // the game port's own voices (set_audio_mix), added after the cores
    std::uint64_t tick;                         // the batch's moment (IOP cycles)
};

}  // namespace ps2
