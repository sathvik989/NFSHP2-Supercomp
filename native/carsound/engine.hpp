#pragma once

// (H109, the lead 2026-11-18: "We are writing a native implementation, not fixing their code") the port's own player car
// engine sound. The game's PlayerEngineSound (CarSoundEngine.c: UpdateEngineSound, Set, UpdateEngine) is the reference for
// what it does: twelve looped samples of the car's bank (load / coast x engine / exhaust x low / mid / high) crossfaded by
// throttle, their volumes from the ENGINE.LTB / CTB curves by engine level (rpm / MaxRPM x 440), their pitch bent by the
// level, the engine / exhaust balance by the camera (Sound.Timbre). Ours plays it through the port's mixer (mixer.hpp),
// each car a positioned source heard on its player's side of the screen, for any number of players.
//
// Now: every player's car while two or more players race in Modern mode (the game voices player engines for players 1 / 2
// only; players 3 / 4 had an AI racer's), each as the game voices a split-screen player's (one voice a sample at its
// screen side's azimuth); the game's own engine sound for those cars runs silent (PlayerEngineSound::Update /
// AIEngineSound::Update at volume 0). Off: NFS_CARSOUND=0.

namespace native::carsound {

void frame();  // once a displayed frame (render_hooks.cpp), the game thread

// AIEngineSound::Update for a car our engine plays: true when the game's should run silent
bool replaces(unsigned car);

}  // namespace native::carsound
