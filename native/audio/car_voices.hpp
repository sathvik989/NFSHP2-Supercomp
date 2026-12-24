#pragma once

// (native audio S2b, NATIVE_AUDIO/cars.md (b)) players 3 / 4's car sounds that the game never voices: their cars are driver
// numbers 2 / 3, so Car::Car gives them an AI racer's sound object, and as player cars they never enter the nearest-N set
// that activates one - no tyres, skids, landings or horn at all. Ours, from the same car values EA's code reads (read only),
// with EA's samples (SOUND\INGAME, the car's own bank's horn) and its numbers: PlayerTireSound (CarSoundTires.c: road /
// gravel noise, skids, squall, burnout, metal grate / pothole one-shots, landings and bottoming out, blown tyres /
// cobblestones, the rim scrape) for one tyre object a car (side 0, as the game gives a split-screen player's car), the horn
// while the game's HornSound3d for the car is on (its IsHonking flag). Modern mode, 3-4 players (NFS_AUDIO_CARS4=0: off).
// Never writes the game.

namespace native::audio::car_voices {

void frame(bool racing);  // once a displayed frame (native_audio.cpp), the game thread: voices -> audio::set_voices

}  // namespace native::audio::car_voices
