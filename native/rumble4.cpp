// H109 phase 3 (SPLIT_SCREEN_PLAN.md): the controllers' rumble and the cameras' shake for 4 players.
//
// The game keeps them per player in two-player arrays: PortRumblers[2][2] (tRumbler 0x14: pEnvelope +0, fTime +4,
// fAmplitude +8, nValue +0xC, nValuePrevious +0x10), indexed by the controller port, and CameraShakers[2] (tShaker 0x20:
// vShake +0, pAmplitude +0x10, fTime +0x14, fDuration +0x18, fFrequency +0x1C), indexed by the player number. A car of
// player 3 / 4 hit by another (PortRumbleImpact(port 2 / 3), MaybeCameraShake(player 2 / 3)) wrote past them: port 2's
// rumblers over CameraShakers[0] / [1] (player 1's camera shook wildly), shaker 2 / 3 over Camera::JollyRancherResponse
// (every camera's spring: the top screen's camera broke; the lead's runs 2026-11-17 23:31 / 23:33).
// With the moved tables (players.hpp moved()) players 2 / 3 have their own rumblers and shaker in the reserve, made as the
// game's global constructor makes its own. PortRumble, MaybeCameraShake, GetShake and IsShakeActive with port / player
// 2 / 3 run the game's code on slot 1, with player n's rumblers / shaker and player n (pPlayersByNumber[1]) swapped in for
// the call and swapped back after (no field points into its own object, and no other code runs in between);
// UpdatePortRumblers / UpdateCameraShakers run the game's, then the game's tRumbler::Update / tShaker::Update on players
// 2 / 3's (their rumble to the runtime through SetRumble, joysticks.cpp). Ports / players 0 / 1, and Original: the game's
// code. SnapshotCameraShakers (the game's replays) keeps the two players' shakers.

#include "game/game.hpp"
#include "players.hpp"
#include "views4.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace native::rumble4 {

namespace {

using native::players::kMaxPlayers;
using native::players::kRumbleReady;
using native::players::kRumblers;
using native::players::kShakers;

constexpr std::uint32_t kRumblerSize = 0x14u, kPortRumblers = 2u * kRumblerSize, kShakerSize = 0x20u;
constexpr std::uint32_t kReadyMagic = 0x34424D52u;  // "RMB4"
bool g_reentry_rumblers = false, g_reentry_shakers = false;

bool extra(std::uint32_t n) { return n >= 2u && n < static_cast<std::uint32_t>(kMaxPlayers) && native::players::moved(); }
std::uint32_t rumblers(std::uint32_t n) { return kRumblers + (n - 2u) * kPortRumblers; }
std::uint32_t shaker(std::uint32_t n) { return kShakers + (n - 2u) * kShakerSize; }

void stf(std::uint32_t a, float v) {
    std::uint32_t w;
    std::memcpy(&w, &v, 4);
    ps2::st32(a, w);
}
void swap_words(std::uint32_t a, std::uint32_t b, std::uint32_t bytes) {
    for (std::uint32_t i = 0; i < bytes; i += 4) {
        const std::uint32_t x = ps2::ld32(a + i);
        ps2::st32(a + i, ps2::ld32(b + i));
        ps2::st32(b + i, x);
    }
}

// players 2 / 3's rumblers and shakers, as the game's global constructor makes its own (once; in guest memory, so a save
// state carries them)
void make_slots() {
    if (ps2::ld32(kRumbleReady) == kReadyMagic) return;
    for (std::uint32_t n = 2; n < static_cast<std::uint32_t>(kMaxPlayers); ++n) {
        for (std::uint32_t k = 0; k < 2; ++k) {
            const std::uint32_t r = rumblers(n) + k * kRumblerSize;
            ps2::st32(r, 0);
            ps2::st32(r + 4, 0);
            stf(r + 8, 1.0f);
            ps2::st32(r + 0xC, 0);
            ps2::st32(r + 0x10, 0);
        }
        const std::uint32_t s = shaker(n);
        for (std::uint32_t i = 0; i < 0x18u; i += 4) ps2::st32(s + i, 0);
        stf(s + 0x18, 1.0f);
        stf(s + 0x1C, 17.0f);
    }
    ps2::st32(kRumbleReady, kReadyMagic);
}

// player n in slot 1 for one call of the game's code: its rumblers, its shaker, pPlayersByNumber[1]
struct Borrow {
    std::uint32_t n;
    explicit Borrow(std::uint32_t player) : n(player) { swap(); }
    ~Borrow() { swap(); }
    void swap() const {
        swap_words(game::PortRumblers + kPortRumblers, rumblers(n), kPortRumblers);
        swap_words(game::CameraShakers + kShakerSize, shaker(n), kShakerSize);
        swap_words(native::players::by_number() + 4u, native::players::by_number() + 4u * n, 4u);
    }
};

// the game's fn for port / player 1 with player n borrowed into slot 1 (the other arguments as the caller gave them; the
// result in r2 / f0 as the game's leaves it)
bool borrowed(ps2::Cpu &c, std::uint32_t fn) {
    const std::uint32_t n = c.r[4].w[0];
    if (!extra(n)) return false;
    make_slots();
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        const Borrow b(n);
        c.r[4].sd[0] = 1;
        ps2::call(c, fn, 32);
    }
    c.r[31] = ra;
    return true;
}

// a call of game code, the caller's registers kept; f12 the float argument
std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args, std::uint32_t f12 = 0) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        int r = 4;
        for (std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        std::memcpy(&c.f[12], &f12, 4);
        ps2::call(c, fn, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}

// the game's update of its own (the hook's function called again with the guard up), then fn's work on players 2 / 3
bool after_game(ps2::Cpu &c, bool &guard, std::uint32_t fn, void (*extra_work)(ps2::Cpu &)) {
    if (guard || !native::players::moved()) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        guard = true;
        ps2::call(c, fn, 32);
        guard = false;
    }
    c.r[31] = ra;
    make_slots();
    extra_work(c);
    return true;
}

// UpdatePortRumblers(void): then ports 2 / 3: their two rumblers, and on a change SetRumble(port, rumbler 1 > 0x80,
// rumbler 0) when the controller can rumble (as the game's loop)
bool update_port_rumblers(ps2::Cpu &c) {
    return after_game(c, g_reentry_rumblers, game::UpdatePortRumblers, [](ps2::Cpu &cpu) {
        const std::uint32_t elapsed = ps2::ld32(game::RealTimeElapsed);
        for (std::uint32_t n = 2; n < static_cast<std::uint32_t>(kMaxPlayers); ++n) {
            bool changed = false;
            for (std::uint32_t k = 0; k < 2; ++k) changed |= call(cpu, game::tRumbler_Update, {rumblers(n) + k * kRumblerSize}, elapsed) != 0;
            if (!changed) continue;
            const std::uint32_t type = call(cpu, game::GetJoystickType, {n}) & 0xFFu;
            if (call(cpu, game::CanRumble, {type}) & 0xFFu) {
                const std::int32_t big = static_cast<std::int32_t>(ps2::ld32(rumblers(n) + kRumblerSize + 0xC));
                call(cpu, game::SetRumble, {n, big > 0x80 ? 1u : 0u, ps2::ld8(rumblers(n) + 0xC)});
            }
        }
    });
}

// UpdateCameraShakers(void): then players 2 / 3's shakers
bool update_camera_shakers(ps2::Cpu &c) {
    return after_game(c, g_reentry_shakers, game::UpdateCameraShakers, [](ps2::Cpu &cpu) {
        const std::uint32_t elapsed = ps2::ld32(game::WorldTimeElapsed);
        for (std::uint32_t n = 2; n < static_cast<std::uint32_t>(kMaxPlayers); ++n) call(cpu, game::tShaker_Update, {shaker(n)}, elapsed);
    });
}

// PortRumble(int port, float, float const*, tEnvelope*, bool), MaybeCameraShake(int player, bVector3*),
// GetShake(int player, bVector3*), bool IsShakeActive(int player)
bool port_rumble(ps2::Cpu &c) { return borrowed(c, game::PortRumble); }
// ApplyCameraShake(int view_id, bMatrix4 *) (phase 4): views 1 / 3 shake by player 1's shaker, view 2 by player 2's, others
// not at all; players 3 / 4's views (10 / 11, views4.hpp) by theirs: the game's code for view 2 with player n borrowed
bool apply_camera_shake(ps2::Cpu &c) {
    const std::int32_t view = static_cast<std::int32_t>(c.r[4].w[0]);
    const std::uint32_t n = static_cast<std::uint32_t>(view - native::views4::kFirstView + 2);
    if (view < native::views4::kFirstView || !extra(n)) return false;
    make_slots();
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        const Borrow b(n);
        c.r[4].sd[0] = 2;
        ps2::call(c, game::ApplyCameraShake, 32);
    }
    c.r[31] = ra;
    return true;
}
bool maybe_camera_shake(ps2::Cpu &c) { return borrowed(c, game::MaybeCameraShake); }
bool get_shake(ps2::Cpu &c) { return borrowed(c, game::GetShake); }
bool is_shake_active(ps2::Cpu &c) { return borrowed(c, game::IsShakeActive); }

}  // namespace

}  // namespace native::rumble4

NFS_NATIVE(game::UpdatePortRumblers_hook, "UpdatePortRumblers", native::rumble4::update_port_rumblers);
NFS_NATIVE(game::UpdateCameraShakers_hook, "UpdateCameraShakers", native::rumble4::update_camera_shakers);
NFS_NATIVE(game::PortRumble_hook, "PortRumble", native::rumble4::port_rumble);
NFS_NATIVE(game::MaybeCameraShake_hook, "MaybeCameraShake", native::rumble4::maybe_camera_shake);
NFS_NATIVE(game::GetShake_hook, "GetShake", native::rumble4::get_shake);
NFS_NATIVE(game::IsShakeActive_hook, "IsShakeActive", native::rumble4::is_shake_active);
NFS_NATIVE(game::ApplyCameraShake_hook, "ApplyCameraShake", native::rumble4::apply_camera_shake);
