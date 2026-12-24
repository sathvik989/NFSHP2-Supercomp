#pragma once

// (native audio S2a, NATIVE_AUDIO/core.md 5.2 / 6) our engine's core beside the sound chip: the banks the game loaded, read
// by us from the disc; a read-only tap of the chip's register writes; our voices playing the named samples with those
// parameters (native/rust_assets src/audio.rs). Nothing it does reaches the game, the IOP or the chip.
//
//   NFS_AUDIO_NATIVE=1   on (off by default)
//   NFS_AUDIO_VERIFY=1   check mode: every voice we play compared with the chip's copy, sample for sample
//   NFS_AUDIO_REPLACE=1  the mixer takes our voices in place of the chip's copy (Original: the chip's quality, the same bits;
//                        Modern: our sinc between the samples, S2b)
//   NFS_AUDIO_DUMP=<dir> native.wav (ours), chip_voices.wav (the chip's copy of the same voices), voices.log; (S2b)
//                        bus_p1..4.wav (each player's native-only voices), native_voices.log
//
// (S2b, core.md 8) the port's own voices on the same engine and bus (src/voices.rs), with the Rust mixer (on by default):
// carsound's engines (players 3 / 4's, every player's in Modern split screen) and players 3 / 4's tyres, skids, surfaces,
// landings and horn (car_voices.cpp), placed from every player's camera. Read-only taps of the game; Original unchanged.
//
//   NFS_AUDIO_3D=1       our own placement from the world positions (the native-only voices; with NFS_AUDIO_NATIVE and
//                        NFS_AUDIO_REPLACE also the chip voices of the cars' sound objects); off: the game's own pan
//   NFS_AUDIO_CARS4=0    no tyres / skids / horn for players 3 / 4 (on in Modern with 3-4 players)

#include <cstdint>
#include <vector>

namespace native::audio {

bool on();
void frame();  // once a displayed frame (render_hooks.cpp), the game thread: the game's sound regions -> our bank map;
               // (S2b) the emitters, the listeners and every client's voices -> the engine

// (S2b) one voice of the port's own (voices.rs NativeSource, field for field)
struct Voice {
    std::uint32_t id = 0;        // stable while it plays
    std::uint32_t serial = 0;    // a new value starts it again (a one-shot played again)
    const float *pcm = nullptr;  // mono, -1..1, kept alive by its owner for the run
    std::uint32_t length = 0, loop = 0, looping = 1, start = 0;
    float rate = 0;  // Hz
    float gain = 0;  // linear, 1 = a full-scale chip voice
    float pan = 0;   // the game's stereo pan, -1 .. 1
    float position[3] = {};
    std::uint32_t positioned = 0;
    std::int32_t owner = -1;  // the player whose screen it belongs to, -1: the nearest camera's
    std::uint32_t kind = 0;   // 0 engine, 1 tyres / surfaces, 2 horn, 3 other
};
static_assert(sizeof(Voice) == 72);

enum Client { kCarsound = 0, kCarVoices = 1, kBackfire = 2, kClients };

// the Rust mixer is there and on (PS2_RUST_MIXER not 0): the port's voices go through the engine's bus
bool rust_mixer();
// a client's voices for this frame (replaces its last; sent to the engine at frame())
void set_voices(Client client, const std::vector<Voice> &voices);

// (S5's wiring, surround.cpp) each chip voice's emitter read from the game (read-only): the car whose sound objects hold the
// voice's bSample (its State.Position, its player or -1), or the helicopter's rotor (Chopper CurrentPos). Indexed by chip
// voice (bVoice m_VoiceId, 0..47); false when no race is running.
struct VoiceEmitter {
    bool has = false, chopper = false, engine = false;  // engine: the car's EngineSound object holds it
    std::int32_t owner = -1;
    float position[3] = {};
};
bool voice_emitters(VoiceEmitter (&out)[48]);

}  // namespace native::audio
