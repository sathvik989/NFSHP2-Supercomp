#pragma once

// (H109, the lead 2026-11-18) the port's own sound mixer: every native sound the port plays goes through here, mixed into
// the SPU2's output (ps2::set_audio_mix, which holds one callback: this). The game thread publishes, once a frame, what
// plays (sources: a looped sample, its rate, gain, pan, where it is in the world and whose screen it belongs to) and who
// hears it (listeners: every player's camera); the mixer's thread (the SPU2's) plays them, keeping each source's sample
// position by its id. The speaker layout lives in one place only (stereo now: the game's own pan law); 5.1 / 7.1 / Atmos
// later replace it with gains per speaker from the same positions. Clients (gt3_engine.cpp, the add-on cars' engines) mix
// themselves in too.
//
// Quality (the lead: "the highest possible quality available"): a windowed-sinc resampler (Kaiser, 32 taps, band-limited
// to the lower of the source's and the output's rate: no aliasing when a sample is pitched up), float mixing, the gains
// eased per sample (no zipper noise). Not the SPU's 4-point Gaussian interpolation, which dulls the top of a 22 kHz sample.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace native::mixer {

inline constexpr int kMaxListeners = 4;

// a decoded sample: mono, -1..1, looping from `loop` to its end
struct Sound {
    const float *pcm = nullptr;
    std::size_t length = 0, loop = 0;
};

struct Source {
    std::uint32_t id = 0;  // stable while it plays: its sample position is kept under it
    Sound sound;
    float rate = 0;              // its playback rate (Hz)
    float gain = 0;              // linear, 1 = a full-scale voice (the mixer eases to it: no clicks)
    float pan = 0;               // stereo: the game's pan (-1 left .. 1 right, the sound driver's -127..127 / 127)
    float position[3] = {};      // in the world (the game's metres), for the speaker layouts to come
    int owner = -1;              // the player whose screen it belongs to (split screen), -1: none
};

struct Listener {
    bool on = false;
    float position[3] = {};
};

// game thread: what plays from now on (replaces the last frame's; a source missing from it stops)
void publish(const std::vector<Source> &sources, const Listener (&listeners)[kMaxListeners]);

// game thread: the game's pan law (bSnd_nArraydBPanTable: 256 gains, 0x3FFF = 1, index pan + 127 for the left)
void set_pan_law(const float (&table)[256]);

// a native client mixing itself into the same output (called on the mixer's thread, the SPU2's scale)
void add_client(std::function<void(std::int32_t *lr, std::size_t frames)> mix);

// one sample of a looped sound at `pos` (frames), played `step` frames a sample of the output: the resampler above, for the clients too (H160, the lead
// 2026-12-17 "upgrade everything": the add-on cars' engines were linear). looped: it has been round once - before the loop's start is then its end
float resample(const Sound &sound, double pos, double step, bool looped);

}  // namespace native::mixer
