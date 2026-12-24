#pragma once

// (native audio S3, NATIVE_AUDIO/police_events.md) the police: sirens played by our engine.
//
// The chip-backed police voices (the AI cops' and players 1 / 2's sirens, the helicopter, the crashes) are already played by
// the core's mirror (S2a: named by sample, checked against the chip); src/audio_police.rs counts them as a class, writes the
// chip's sirens to a file of their own and, when asked, takes the chip's sirens out of the mix. This side is the game thread:
// a siren model of our own per cop car, read-only from game state (Car +0x838 TheSirenMode, the car's position, the players'
// cameras), with the rules EA's SirenSound3d / Sound3d / BaseAICarSound use (police_events.md section 1), played through the
// port's mixer (carsound/mixer.hpp add_client) from our own decode of the InGame bank's CopSiren01-03.
//
//   Original (and Modern with no fix on): our sirens only where the game has no chip voice - players 3 / 4's cop cars in
//   split-screen Be A Cop (Car::Car gives them an AI car sound that UpdateCarSounds never activates).
//   NFS_SIREN_FIX=<list> (Modern only; a comma list or `all`): every cop's siren is ours and the chip's are left out of the mix;
//     xfade    a 2 s equal-power crossfade at the 17 s pattern switch (EA: a hard Stop + Play)
//     slots    a cop's siren plays whenever it is on and in range, whatever EA's 6 / 3 car sound slots say (EA: cut when
//              6 (3) other cars are nearer, restarted from the sample's start when ranked again)
//     doppler  the Doppler pitch from a smoothed speed that ignores camera cuts / the nearest camera changing (EA: the jump
//              in the distance passes into the pitch when under 80 m/s)
//     volume   the envelope capped at 1, no x1.5 (EA: an AI siren's volume x1.5 goes past the chip's range: wraps)
//   NFS_AUDIO_POLICE=0: this part off (the S2a core alone).
// Nothing here writes game, IOP or chip state.

namespace native::audio::police {

void frame();  // once a displayed frame, the game thread (native_audio.cpp frame())

}  // namespace native::audio::police
