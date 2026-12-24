// Network play by streamed cars (lan_stream.cpp): each device its own one-player race, the other players' cars fed from their owners' devices.
#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::lan_stream {

bool wanted();  // NFS_LAN_STREAM=1: the lobby's race is a streamed one
bool on();
bool waiting();  // ready at the start screens, the others not yet
// the devices' list (ps2::net_begin's), every player's car type and device (players in the devices' order), how many players, which device this is
bool begin(const char *list, const std::int16_t *cars, const int *device, int count, int ai, int mydev, std::uint32_t seed);  // (ai: the host's AI opponents, their car types behind the players')
void end();
void drivers(ps2::Cpu &c);                 // after the game's SetupCarsForRace: the AI racers become the other players
int players();                  // (0 without a streamed race)
int mine();                     // this device's first player
int locals();                   // this device's players (2: the game's split screen)
bool is_local(int player);
std::uint32_t car_of(int player);
bool paused(int player);
bool lost(int player);
bool puppet(std::uint32_t car); // another player's car on this device: no AI thinking for it
bool finish_car(ps2::Cpu &c);   // Race::FinishCar (cops4.cpp's hook asks): another player's car is finished by its device's word only
bool get_name(ps2::Cpu &c);
bool all_finished(ps2::Cpu &c);
bool simulate_finish(ps2::Cpu &c);
bool monitor_spike_belts(ps2::Cpu &c);  // the spike strips' check never acts on a puppet
bool add_spike_strip(ps2::Cpu &c);
bool delete_spike_strips(ps2::Cpu &c);
bool create_barricade(ps2::Cpu &c);
bool barricade_poof(ps2::Cpu &c);
bool barricade_gone(ps2::Cpu &c);
bool try_teleport(ps2::Cpu &c);
bool request_roadblock(ps2::Cpu &c);
bool launch_rocket(ps2::Cpu &c);
bool launch_bomb(ps2::Cpu &c);
bool teleporter(ps2::Cpu &c);   // TrafficTeleporter::DoTimestep: only the game's own six traffic cars
bool post_message(ps2::Cpu &c); // the hook: the start together
float race_step(unsigned long long fields);  // the race clock: this loop's step, seconds (0: no word) - PrepareRealTimestep's hook asks
bool unpause_asked(std::uint32_t reason);  // the Pause Menu asks the race (RequestUnPause): true = not for this player (a joiner's Restart)
void frame(ps2::Cpu &c);        // each picture: this device's car out, the others' in

}  // namespace native::lan_stream
