// The in-race car changer (car_changer.cpp): L2 in the pause menu, Modern mode
#pragma once

namespace ps2 { struct Cpu; }

namespace native::car_changer {

// once a frame from the ServiceResourceLoading hook
void tick(ps2::Cpu &c);
// its list is up (the handling panel stays shut meanwhile)
bool is_open();
// (H119, the car tester) the race again in car type `type` (its first offered skin), as the list's Cross; the player's car type
void change_car(ps2::Cpu &c, int type);
int player_car();

}  // namespace native::car_changer
