#pragma once
// (H159) the lighting studio's camera: the main menu's STUDIO race opens in it. Not photo mode (photo_mode.cpp), which stays as it is.
#include "ps2/cpu.hpp"

namespace native::studio_cam {

void set_session(bool on);  // the main menu: STUDIO's race starts / back at the menu
bool session();
void tick(ps2::Cpu &c);  // the game thread, once a frame

}  // namespace native::studio_cam
