#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

// (H109 phase 7) Be A Cop with 3 / 4 players: any player a cop or a racer (cops4.cpp)
namespace native::cops4 {

// Player::RenderHud for a cop player with its cop (hud4.cpp's handler: true = done)
bool render_hud(ps2::Cpu &c);

// the game's player cop index for player n's calls (its HUD, its track map): player 3's cop, -1 for the game's own
int slot_for_player(int n);

// the players' roles in Be A Cop (true: a cop): the options' rows (becop_roles.cpp)
bool is_cop(int n);

// Player::StartScore's event held (QUOTA_FILLED of the cops' win held by EndPullover while a human racer is free)
bool hold_score(std::uint32_t event);

// the player cop index set to player n's cop for this scope (nothing for any other player / race)
class Scope {
public:
    explicit Scope(int n);
    ~Scope();
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;

private:
    std::uint32_t mgr_ = 0, old_ = 0;
};

}  // namespace native::cops4
