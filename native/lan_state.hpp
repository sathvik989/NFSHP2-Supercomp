// The small state of a car on the wire (the LAN redesign, lan_redesign/DESIGN.md part 4, SMALL_STATE.md): 92 bytes instead of the 626 packed
// ones - what a puppet (a car another device owns: no AI, no physics here) needs for its picture, its sound and a hit; the receiver rebuilds the
// rest the way the game's own replay does after a restore (CarState::DoSnapshot).
#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::lan_state {

inline constexpr int kSmall = 92;
// bytes 90 and 91 of a record are not the state's: free for the sender (pack_small writes 0; unpack_small does not read them)
inline constexpr int kSpare = 90;

int pack_small(std::uint32_t state, std::uint8_t *out);  // the CarState at `state` into out (kSmall bytes of room): the bytes written (kSmall)
// a received record into the CarState at `state` (the car's own, Car +0x40, or a copy of one: its pCarInfo is read), and the rest rebuilt: the
// wheels' and brakes' matrices by the game's CarState::CalculateWheelMatrices, GeometryPosition, Angle, ForwardSpeed, VelocityMagnitude,
// nWheelsTouchingGround. false: not a record (its size)
bool unpack_small(ps2::Cpu &c, std::uint32_t car, std::uint32_t state, const std::uint8_t *in, int bytes);
// NFS_LAN_SMALL_CHECK=1: a car this device owns packed, unpacked into a scratch copy of its state, and the largest differences against the
// real state logged every 600 calls a car (call it once a step for each owned car)
void self_check(ps2::Cpu &c, std::uint32_t car);

}  // namespace native::lan_state
