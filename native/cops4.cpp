// H109 phase 7 (the lead, 2026-11-18 / 19): Be A Cop with 3 / 4 players, any of them a cop or a racer (1 .. 4 cops; the
// lead 2026-11-19: "make it configurable, if 3 players want to be cops or 1 or 4"): chosen in the race options (the lead's
// design 2026-12-18: becop_roles.cpp's rows "Player n: Cop / Racer"; NFS_COPS=1,3 a test's default: the cop players'
// numbers); by default player 1 the cop, the others racers. Two players too when the roles are not the game's (player 2 a
// cop, or both cops: becop_roles::custom()); the game's own roles: the game's code alone.
//
// The game's Be A Cop has one human cop. RaceCoordinator::InitCars, after the AI cops, calls AddCopCarToRace(0, true):
// tCopManager::CreateCop makes a tPlayerCop on CarTable[0] (player 1's car, a racing car like the others) at Cops[
// nNumAICops] (nPlayerCopIndex) and puts the car at the first speed trap of the track's direction. Everything else asks
// for "the" player cop through nPlayerCopIndex: tCopManager::RequestPursuit (in Be A Cop only the player cop pursues),
// tPursuit::IsChasedCarStoppable, tAICop::IsValidPursuitTarget, tPlayerCop's Think / ChangeChaseTarget, the player's
// input mode / joystick events / HUD / track map, and BeACopThink (the cop wins with every other racing car arrested:
// nBeACopNumArrestsMade == NumRacingCars - 1). Two players: player 1 the cop, player 2 the racer (CarTable[0] / [1]).
//
// Ours (the cheapest step: the game's code, told which cop): when a race has players 3 / 4 (players.cpp) and is Be A Cop,
// - AddCopCarToRace(0, true): the game's on the first cop player's car (at CarTable[0] for the call: the game's player
//   cop), then a tPlayerCop (the game's constructor) on every other cop player's car in the next Cops[] slots, placed by
//   the first one's (across the road, then behind);
// - while the game runs a function for a cop player or for its cop (the list above, and its circle: RealDriver::
//   JoyHandler_HonkHorn -> BeACopToggleSirenAndLights), nPlayerCopIndex is that cop's; the hooks only SET it (and the
//   arrests shown) and let the game's code run in its own context (2026-11-19: nested calls of the arrest / the HUD came
//   back with another stack, sounds inside them waited on the IOP forever); the next hook puts the game's back (settle);
// - the cop players' cars are no racers to the cops: SelectCarToChase does not see them (FinishReason set for the call),
//   the AI cops' IsValidPursuitTarget says no, the arrests the game's checks see are counted from the racers still free;
// - each arrest's NIS / busted text / score / lights for the cop who made it; one count for the cops (the game's
//   nBeACopNumArrestsMade); the race ends for all cops together, and for all human racers together (BeACopThink);
//   the release's "a human racer arrested: the cops won" waits for the last free human racer (end_pullover).
// Original mode, races without players 3 / 4, and every other race: nothing changes.

#include "cops4.hpp"
#include "lan_stream.hpp"

#include "becop_roles.hpp"
#include "game/game.hpp"
#include "modern_memory.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace native::cops4 {

namespace {

// tCopManager: nNumAICops +4, nNumCops +8, nPlayerCopIndex +0xC, Cops[7] +0x10 (both builds)
constexpr std::uint32_t kNumCops = 0x8u, kPlayerCopIndex = 0xCu, kArrestsMade = 0x2900u;  // nBeACopNumArrestsMade +0x2900
// Cops[7] +0x10; with the raised limits Cops[32] at +0x2920 (toggles.txt H48c)
std::uint32_t cops() { return native::modern_memory::limits_on() ? 0x2920u : 0x10u; }
std::uint32_t max_cops() { return native::modern_memory::limits_on() ? 32u : 7u; }
// tCop: pMyPursuit +0, pMyCar +4; tPlayerCop 0x34 bytes
constexpr std::uint32_t kPlayerCopSize = 0x34u;
// Car: MyDriver +0x14, pRacingCar +0x1C, State +0x40 (Position +0x20, BodyMatrix +0x50, Angle +0x364);
// RacingCar FinishReason +0x12 (int16); Race NumRacingCars +0x18; World CopCarPos +0x24, CarTable[14] +0x2C (both builds)
constexpr std::uint32_t kCarMyDriver = 0x14u, kCarRacing = 0x1Cu, kCarPosition = 0x60u, kCarSide = 0x90u + 0x10u, kCarForward = 0x90u,
                        kCarAngle = 0x40u + 0x364u, kFinishReason = 0x12u;
constexpr std::uint32_t kRaceNumRacingCars = 0x18u, kWorldCopCarPos = 0x24u;
// Car CarIndex +8 (int16); tPursuit pChasedCar +0x10; eRaceFinishReason BE_THE_COP_WON 4 / LOST 5 (both builds)
constexpr std::uint32_t kCarIndex = 0x8u, kPursuitChasedCar = 0x10u;
constexpr std::uint16_t kCopWon = 4u, kCopLost = 5u;
// Race pTimeAroundTrackTable +0x6B0; Car pCarTypeInfo +0xC; CarTypeInfo CarClass +0xE6 (int8) (both builds)
constexpr std::uint32_t kRaceTimeAroundTrack = 0x6B0u, kCarTypeInfo = 0xCu, kCarClass = 0xE6u;
// World::CarTable: +0x2C, +0x1730 with the raised limits (modern_memory.cpp: toggles.txt moves it)
std::uint32_t car_table() { return native::modern_memory::limits_on() ? 0x1730u : 0x2Cu; }
constexpr std::uint32_t kBeACop = game::TheRaceParameters + 0x274u;
constexpr std::uint32_t kNumPlayerCars = game::TheRaceParameters + 0x30u;  // RaceParameters::NumPlayerCars (both builds)
constexpr std::uint32_t kVector = native::modern_memory::kScratch + 0xF80u;  // a bVector3 for ResetToPosition (0x10)
constexpr float kBeside = 5.0f, kBehind = 9.0f;
constexpr int kPlayers = 4;

// this race's human cops: [0] the game's player cop (the first cop player's), then ours; their player (0..3), tPlayerCop,
// car and Cops[] slot
struct Cop {
    int player = -1;
    std::uint32_t cop = 0, car = 0;
    int slot = -1;
};
Cop g_cops[kPlayers];
int g_num = 0;
std::uint32_t g_mgr = 0;
std::uint32_t g_racers[kPlayers] = {};  // the human racers' cars
int g_num_racers = 0;
int g_owner[64];                        // CarPullovers[car index]: the Cops[] slot of the cop who made it (-1: the game's)
bool g_hold = false, g_held = false;    // the cops' win held in EndPullover (end_pullover)
bool g_reentry = false;

std::uint32_t mgr() { return ps2::ld32(game::pCopManager); }

// this race is ours (its human cops made, the cop manager still the one)
bool active() {
    const std::uint32_t m = mgr();
    return g_num > 0 && m && m == g_mgr && ps2::ld32(m + cops() + 4u * static_cast<std::uint32_t>(g_cops[0].slot)) == g_cops[0].cop;
}

const Cop *cop_of_car(std::uint32_t car) {
    for (int i = 0; car && i < g_num; ++i)
        if (g_cops[i].car == car) return &g_cops[i];
    return nullptr;
}
const Cop *cop_of_tcop(std::uint32_t cop) {
    for (int i = 0; cop && i < g_num; ++i)
        if (g_cops[i].cop == cop) return &g_cops[i];
    return nullptr;
}
const Cop *cop_of_pursuit(std::uint32_t pursuit) {  // the human cop whose chase it is (tCop::pMyPursuit +0)
    for (int i = 0; pursuit && i < g_num; ++i)
        if (ps2::ld32(g_cops[i].cop) == pursuit) return &g_cops[i];
    return nullptr;
}
int player_number(std::uint32_t p) { return p ? static_cast<int>(ps2::ld32(p + 0x10u)) : -1; }  // Player::PlayerNumber (both builds)
const Cop *cop_of_player(std::uint32_t p) {
    const int n = player_number(p);
    for (int i = 0; i < g_num; ++i)
        if (g_cops[i].player == n) return &g_cops[i];
    return nullptr;
}
bool is_racer_car(std::uint32_t car) {
    for (int i = 0; car && i < g_num_racers; ++i)
        if (g_racers[i] == car) return true;
    return false;
}

std::uint32_t car_at(std::int32_t i) {  // World::CarTable[i]
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    return world ? ps2::ld32(world + car_table() + 4u * static_cast<std::uint32_t>(i)) : 0u;
}
std::int32_t num_cars() {  // the cars before the cops: CarTable[0 .. CopCarPos)
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    return world ? static_cast<std::int32_t>(ps2::ld32(world + kWorldCopCarPos)) : 0;
}
// the race's car driven by DriverInfo `driver` (0: none)
std::uint32_t car_of_driver(std::uint32_t driver) {
    for (std::int32_t i = 0; driver && i < num_cars() && i < 64; ++i)
        if (const std::uint32_t k = car_at(i); k && ps2::ld32(k + kCarMyDriver) == driver) return k;
    return 0;
}
std::uint32_t car_of_player(int n) { return car_of_driver(native::players::player_driver(n)); }
std::int32_t index_of_car(std::uint32_t car) {  // its place in World::CarTable (-1: none)
    for (std::int32_t i = 0; car && i < num_cars() && i < 64; ++i)
        if (car_at(i) == car) return i;
    return -1;
}
// World::CarTable[at] holds `car` for this scope (the two entries swapped, so a loop over the table sees the same cars):
// the game's Be A Cop code takes CarTable[0] / [1] as the cop's / the racer's cars (CreateCop, BeACopThink); with players
// 3 / 4 the table's order is another (2026-11-19: players 4, 3, 1, 2, then the AI)
class CarAt {
public:
    CarAt(std::int32_t at, std::uint32_t car) {
        const std::int32_t from = index_of_car(car);
        if (from < 0 || from == at) return;
        const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
        a_ = world + car_table() + 4u * static_cast<std::uint32_t>(at), b_ = world + car_table() + 4u * static_cast<std::uint32_t>(from);
        const std::uint32_t was = ps2::ld32(a_);
        ps2::st32(a_, car), ps2::st32(b_, was);
    }
    ~CarAt() {
        if (!a_) return;
        const std::uint32_t car = ps2::ld32(a_);
        ps2::st32(a_, ps2::ld32(b_)), ps2::st32(b_, car);
    }
    CarAt(const CarAt &) = delete;
    CarAt &operator=(const CarAt &) = delete;

private:
    std::uint32_t a_ = 0, b_ = 0;
};

std::uint16_t finish_reason(std::uint32_t car) {  // its RacingCar's FinishReason (0 racing; no racing car: 0)
    const std::uint32_t racing = car ? ps2::ld32(car + kCarRacing) : 0u;
    return racing ? ps2::ld16(racing + kFinishReason) : 0u;
}
bool racing(std::uint32_t car) { return car && ps2::ld32(car + kCarRacing) && finish_reason(car) == 0; }
// a human racer still racing (but `except`'s car), or 0
std::uint32_t free_racer(std::uint32_t except = 0) {
    for (int i = 0; i < g_num_racers; ++i)
        if (g_racers[i] != except && racing(g_racers[i])) return g_racers[i];
    return 0;
}

float ldf(std::uint32_t a) {
    const std::uint32_t w = ps2::ld32(a);
    float f;
    std::memcpy(&f, &w, 4);
    return f;
}
void stf(std::uint32_t a, float f) {
    std::uint32_t w;
    std::memcpy(&w, &f, 4);
    ps2::st32(a, w);
}

// the game's function fn (its hooked entry) with nPlayerCopIndex = slot (-1: unchanged) for the call, the handler then
// returns true. Only for code without sound or deep calls (Think, the HUD's features, Race::Init, BeACopThink, ...)
void settle(ps2::Cpu &c);
void defer_index(int slot);
bool run(ps2::Cpu &c, std::uint32_t fn, int slot) {
    settle(c);
    const std::uint32_t m = mgr();
    const std::uint32_t old = m ? ps2::ld32(m + kPlayerCopIndex) : 0;
    const ps2::Reg128 ra = c.r[31];
    std::uint32_t kept[10];
    for (int i = 0; i < 8; ++i) kept[i] = c.r[16 + i].w[0];
    kept[8] = c.r[29].w[0], kept[9] = c.r[30].w[0];
    {
        ps2::NoUnwind hold;
        g_reentry = true;
        if (slot >= 0) ps2::st32(m + kPlayerCopIndex, static_cast<std::uint32_t>(slot));
        ps2::call(c, fn, 32);
        for (int i = 0; i < 10; ++i)
            if (kept[i] != c.r[i < 8 ? 16 + i : 21 + i].w[0])
                std::fprintf(stderr, "[cops4] frame %u: %08X returned with r%d %08X (was %08X)\n", static_cast<unsigned>(ps2::frame_count()), fn,
                             i < 8 ? 16 + i : 21 + i, c.r[i < 8 ? 16 + i : 21 + i].w[0], kept[i]);
        if (slot >= 0) ps2::st32(m + kPlayerCopIndex, old);  // (slot -1: the game's own writes stay: CreateCop sets it)
        g_reentry = false;
    }
    c.r[31] = ra;
    return true;
}

std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        int r = 4;
        for (std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        ps2::call(c, fn, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}

bool role(int n) { return native::becop_roles::is_cop(n); }  // (the options' rows: becop_roles.cpp)

// the k-th of our cops' cars (k >= 1) placed by the game's cop car `first`: k odd across the road from it (its place
// mirrored over the road's middle: the nearest main route point, Position +0, Direction +0xC, LeftWidth +0x18,
// RightWidth +0x1C; no route point near: beside it, 5 m), k even on its side; (k - 1) / 2 x 9 m behind; facing its way
void place_cop_car(ps2::Cpu &c, std::uint32_t car, std::uint32_t first, int k) {
    float x = ldf(first + kCarPosition), y = ldf(first + kCarPosition + 4u);
    const float z = ldf(first + kCarPosition + 8u);
    bool mirrored = false;
    if (k & 1) {
        stf(kVector, x), stf(kVector + 4u, y);
        std::uint32_t point;
        {
            const ps2::Cpu saved = c;
            ps2::NoUnwind hold;
            c.r[4].sd[0] = static_cast<std::int32_t>(game::TheTrackRouteManager), c.r[5].sd[0] = static_cast<std::int32_t>(kVector);
            c.r[6].sd[0] = 0x10;  // the racing routes (not the traffic's)
            const float max = 60.0f, dat = 0.0f;
            std::memcpy(&c.f[12], &max, 4), std::memcpy(&c.f[13], &dat, 4);
            ps2::call(c, game::TrackRouteManager_FindClosestPoint, 32);
            point = c.r[2].w[0];
            c = saved;
        }
        if (point) {
            float dx = ldf(point + 0xCu), dy = ldf(point + 0x10u);
            const float len = std::sqrt(dx * dx + dy * dy);
            if (len > 0.001f) {
                dx /= len, dy /= len;
                const float lx = -dy, ly = dx;  // across the road
                const float half = (ldf(point + 0x18u) - ldf(point + 0x1Cu)) * 0.5f;
                const float cx = ldf(point) + lx * half, cy = ldf(point + 4u) + ly * half;
                const float across = (x - cx) * lx + (y - cy) * ly;
                if (std::fabs(across) >= 2.5f) {
                    x -= 2.0f * across * lx, y -= 2.0f * across * ly;
                    mirrored = true;
                }
            }
        }
        if (!mirrored) x += kBeside * ldf(first + kCarSide), y += kBeside * ldf(first + kCarSide + 4u);
    }
    const float back = kBehind * static_cast<float>((k - 1) / 2 + (k & 1 ? 0 : 1));
    x -= back * ldf(first + kCarForward), y -= back * ldf(first + kCarForward + 4u);
    // (a test's) NFS_COPS4_NEAR=1: the first of ours 12 m behind the first human racer's car, its way (an arrest without
    // driving there)
    std::uint32_t angle_of = first;
    if (const char *e = std::getenv("NFS_COPS4_NEAR"); k == 1 && e && *e == '1' && g_num_racers > 0) {
        const std::uint32_t r = g_racers[0];
        x = ldf(r + kCarPosition) - 12.0f * ldf(r + kCarForward), y = ldf(r + kCarPosition + 4u) - 12.0f * ldf(r + kCarForward + 4u);
        angle_of = r;
    }
    stf(kVector, x), stf(kVector + 4u, y), stf(kVector + 8u, z), stf(kVector + 12u, 0.0f);
    {
        const ps2::Cpu saved = c;
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(car), c.r[5].sd[0] = static_cast<std::int32_t>(kVector);
        c.r[6].sd[0] = ps2::ld16(angle_of + kCarAngle);
        const float speed = 0.0f;
        std::memcpy(&c.f[12], &speed, 4);
        ps2::call(c, game::Car_ResetToPosition, 32);
        c = saved;
    }
}

// AddCopCarToRace(DriverInfo *, bool bIsPlayerCop)
bool add_cop_car_to_race(ps2::Cpu &c) {
    if (g_reentry || c.r[5].w[0] == 0) return false;  // an AI cop: the game's
    g_num = g_num_racers = 0, g_mgr = 0;
    for (int &o : g_owner) o = -1;
    const int players = native::becop_roles::humans();
    if (players < 2 || !native::becop_roles::custom() || !native::players::moved() || ps2::ld32(kBeACop) == 0) return false;
    int first = -1;
    for (int n = 0; n < players && n < kPlayers; ++n)
        if (role(n) && car_of_player(n)) { first = n; break; }
    if (first < 0) first = 0;  // (no cop chosen: player 1, the game's)
    for (int n = 0; n < players && n < kPlayers; ++n)
        if (n != first && !role(n))
            if (const std::uint32_t car = car_of_player(n)) g_racers[g_num_racers++] = car;
    {
        CarAt first_car(0, car_of_player(first));  // CreateCop: CarTable[0]'s car the cop
        run(c, game::AddCopCarToRace_hook, -1);
    }
    const std::uint32_t m = mgr();
    const std::int32_t index = m ? static_cast<std::int32_t>(ps2::ld32(m + kPlayerCopIndex)) : -1;
    if (!m || index < 0 || index >= static_cast<std::int32_t>(max_cops())) {
        std::fprintf(stderr, "[cops4] no player cop made\n");
        return true;
    }
    const std::uint32_t cop0 = ps2::ld32(m + cops() + 4u * static_cast<std::uint32_t>(index));
    g_cops[0] = Cop{first, cop0, cop0 ? ps2::ld32(cop0 + 4u) : 0u, index};
    g_num = 1, g_mgr = m;
    for (int n = 0; n < players && n < kPlayers; ++n) {
        if (n == first || !role(n)) continue;
        const std::uint32_t car = car_of_player(n), count = ps2::ld32(m + kNumCops);
        if (!car || count >= max_cops()) {
            std::fprintf(stderr, "[cops4] player %d: no cop (car %08X, cops %u)\n", n + 1, car, count);
            continue;
        }
        const std::uint32_t cop = call(c, game::bMalloc, {kPlayerCopSize, 0u, 0u, 0x10u});
        if (!cop) continue;
        call(c, game::tPlayerCop_ctor, {cop, car, count});
        ps2::st32(m + cops() + 4u * count, cop);
        ps2::st32(m + kNumCops, count + 1u);
        g_cops[g_num] = Cop{n, cop, car, static_cast<int>(count)};
        place_cop_car(c, car, g_cops[0].car, g_num);
        ++g_num;
    }
    std::fprintf(stderr, "[cops4] Be A Cop with %d players: cops", players);
    for (int i = 0; i < g_num; ++i) std::fprintf(stderr, " %d (Cops[%d])", g_cops[i].player + 1, g_cops[i].slot);
    std::fprintf(stderr, ", %d human racer(s)\n", g_num_racers);
    return true;
}

// tPlayerCop::Think / ChangeChaseTarget (tPlayerCop *): a human cop's with its own index
// (the lead, 2026-11-19: player 1's siren came on after player 3's arrest) Think flashes the cop's lights while any
// pullover is active (the game's one player cop's own): each human cop sees its own pullovers only (the others'
// CarPullovers[].bActive hidden for the call; Think plays no sound, so it is run from here)
std::uint32_t pullovers() { return native::modern_memory::limits_on() ? 0x29E0u : 0x58u; }
bool player_cop_think(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    settle(c);
    const Cop *self = cop_of_tcop(c.r[4].w[0]);
    if (!self) return false;
    const std::uint32_t m = mgr();
    std::uint32_t hidden[64] = {};
    for (std::uint32_t i = 0; i < 64; ++i) {
        const std::uint32_t at = m + pullovers() + i * 0x1Cu + 0xCu;
        const int owner = g_owner[i] >= 0 ? g_owner[i] : g_cops[0].slot;
        if ((i < 8 || native::modern_memory::limits_on()) && ps2::ld32(at) && owner != self->slot) hidden[i] = ps2::ld32(at), ps2::st32(at, 0);
    }
    run(c, game::tPlayerCop_Think_hook, self->slot);
    for (std::uint32_t i = 0; i < 64; ++i)
        if (hidden[i]) ps2::st32(m + pullovers() + i * 0x1Cu + 0xCu, hidden[i]);
    return true;
}
bool change_chase_target(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    const Cop *self = cop_of_tcop(c.r[4].w[0]);
    if (!self) return false;
    settle(c);
    defer_index(self->slot);
    return false;  // the game's (not nested: its "request failed" sample waits on the IOP)
}

// Car *tPlayerCop::SelectCarToChase(tPlayerCop *): the other human cops' cars are no target (finished for the call)
bool select_car_to_chase(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    const Cop *self = cop_of_tcop(c.r[4].w[0]);
    if (!self) return false;
    std::uint16_t kept[kPlayers] = {};
    for (int i = 0; i < g_num; ++i) {
        const std::uint32_t r = g_cops[i].car ? ps2::ld32(g_cops[i].car + kCarRacing) : 0u;
        if (&g_cops[i] == self || !r) continue;
        kept[i] = ps2::ld16(r + kFinishReason);
        ps2::st16(r + kFinishReason, kept[i] ? kept[i] : 1u);
    }
    run(c, game::tPlayerCop_SelectCarToChase_hook, self->slot);
    for (int i = 0; i < g_num; ++i) {
        const std::uint32_t r = g_cops[i].car ? ps2::ld32(g_cops[i].car + kCarRacing) : 0u;
        if (&g_cops[i] != self && r) ps2::st16(r + kFinishReason, kept[i]);
    }
    return true;
}

// bool tCopManager::RequestPursuit(tCopManager *, tCop *, Car *target)
bool request_pursuit(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    if (cop_of_car(c.r[6].w[0])) {  // a human cop's car is chased by no one
        c.r[2].sd[0] = 0;
        return true;
    }
    const Cop *self = cop_of_tcop(c.r[5].w[0]);
    if (!self) return false;
    settle(c);
    defer_index(self->slot);
    return false;  // the game's (not nested: speech)
}

// bool tPursuit::IsChasedCarStoppable(tPursuit *): a human cop's pursuit's, with its cop
bool is_chased_car_stoppable(ps2::Cpu &c) {
    // NFS_COP_ARREST_AT=<frame> (tests: GitHub issue 18): from that frame on the first player's car, once chased, is stoppable where it is:
    // the game's own arrest follows (CreatePullover), whatever the police car's distance
    static const std::uint64_t arrest_at = [] { const char *e = std::getenv("NFS_COP_ARREST_AT"); return e ? std::strtoull(e, nullptr, 10) : 0ull; }();
    if (arrest_at && ps2::frame_count() >= arrest_at) {
        static bool told = false;
        const std::uint32_t player = ps2::ld32(native::players::by_index()), its = player ? ps2::ld32(player + 4u) : 0u;
        if (its && ps2::ld32(c.r[4].w[0] + kPursuitChasedCar) == its) {
            if (!told) told = true, std::fprintf(stderr, "[cops4] frame %llu: the first player's car stopped by the police (NFS_COP_ARREST_AT)\n", static_cast<unsigned long long>(ps2::frame_count()));
            c.r[2].sd[0] = 1;
            return true;
        }
    }
    if (g_reentry || !active()) return false;
    const Cop *self = cop_of_pursuit(c.r[4].w[0]);
    if (!self) return false;
    return run(c, game::tPursuit_IsChasedCarStoppable_hook, self->slot);
}

// bool tAICop::IsValidPursuitTarget(tAICop *, Car *, bool): not a human cop's car
bool is_valid_pursuit_target(ps2::Cpu &c) {
    if (g_reentry || !active() || !cop_of_car(c.r[5].w[0])) return false;
    c.r[2].sd[0] = 0;
    return true;
}

// (the lead, 2026-11-19: the cops won with player 4 still free) the arrests the game's checks see, from the racers still
// free: NumRacingCars - 1 - (racing cars but the human cops' not finished). The win at NumRacingCars - 1 (none free), the
// last arrest's NIS at NumRacingCars - 2 (CreatePullover: the one being arrested still free), EndPullover's AI win check
// after its + 1. (The game's own count is of arrest pullovers, the human cops' cars among the racing cars.)
std::uint32_t caught() {
    const std::uint32_t race = ps2::ld32(game::pCurrentRace);
    if (!race) return 0;
    std::int32_t free = 0;
    for (std::int32_t i = 0; i < num_cars() && i < 64; ++i) {
        const std::uint32_t k = car_at(i);
        if (!k || cop_of_car(k) || !ps2::ld32(k + kCarRacing)) continue;
        if (finish_reason(k) == 0) ++free;
    }
    // (the human cops' cars are racing cars too: counted as arrested)
    const std::int32_t n = static_cast<std::int32_t>(ps2::ld32(race + kRaceNumRacingCars)) - 1 - free;
    return static_cast<std::uint32_t>(n < 0 ? 0 : n);
}

// the race over for the cops (the game's cop car finished: BeACopThink / EndPullover, won or lost): our cops' cars finish
// with it (the same reason), and on a loss the human racers still racing (the game finishes its CarTable[1]'s)
void finish_with_first(ps2::Cpu &c) {
    const std::uint32_t race = ps2::ld32(game::pCurrentRace);
    const std::uint16_t reason = finish_reason(g_cops[0].car);
    if (!race || (reason != kCopWon && reason != kCopLost)) return;
    for (int i = 1; i < g_num; ++i)
        if (racing(g_cops[i].car)) {
            call(c, game::Race_FinishCar_Car, {race, g_cops[i].car, 0xFFFFFFFFu, 0u, reason});
            std::fprintf(stderr, "[cops4] the cops %s: player %d's cop car finished with player %d's\n", reason == kCopWon ? "won" : "lost",
                         g_cops[i].player + 1, g_cops[0].player + 1);
        }
    if (reason == kCopLost)
        for (int i = 0; i < g_num_racers; ++i)
            if (racing(g_racers[i])) {
                call(c, game::Race_FinishCar_Car, {race, g_racers[i], 0xFFFFFFFFu, 0u, kCopLost});
                std::fprintf(stderr, "[cops4] the cops lost: a human racer's car finished with them\n");
            }
}

// tCopManager::BeACopThink(tCopManager *): the cops win with every racer arrested (the arrests shown: caught()). It takes
// CarTable[0] / [1] as the cop's / the racer's cars with two players (the time out finishes the racer; the racer done ->
// the cops lost): the game's cop's car at [0], a human racer's at [1] (one still racing, else the last), the racers
// ending together; no human racer: the game's one-player Be A Cop (NumPlayerCars 1 for the call: the AI racers). Then the
// cops' end for ours (finish_with_first).
bool be_a_cop_think(ps2::Cpu &c) {
    if (g_reentry || !active() || !ps2::ld32(game::pCurrentRace)) return false;
    settle(c);  // (the game's own index / count before they are read and put back)
    g_hold = g_held = false;  // (EndPullover's held win: within its call only)
    std::uint32_t racer = free_racer();
    if (!racer && g_num_racers > 0) racer = g_racers[g_num_racers - 1];
    {
        CarAt cop_car(0, g_cops[0].car);
        CarAt racer_car(1, racer);
        const std::uint32_t at = mgr() + kArrestsMade, kept = ps2::ld32(at), players = ps2::ld32(kNumPlayerCars);
        ps2::st32(at, caught());
        if (!racer) ps2::st32(kNumPlayerCars, 1u);
        run(c, game::tCopManager_BeACopThink_hook, g_cops[0].slot);
        ps2::st32(kNumPlayerCars, players);
        ps2::st32(at, kept);
    }
    finish_with_first(c);
    // the cops' state when it changes: the player cop index, the cars' FinishReasons
    static std::uint32_t said = ~0u;
    std::uint32_t now = ps2::ld32(mgr() + kPlayerCopIndex) << 24;
    for (int i = 0; i < g_num; ++i) now ^= static_cast<std::uint32_t>(finish_reason(g_cops[i].car)) << (3 * i);
    for (int i = 0; i < g_num_racers; ++i) now ^= static_cast<std::uint32_t>(finish_reason(g_racers[i])) << (12 + 3 * i);
    if (now != said) {
        said = now;
        std::fprintf(stderr, "[cops4] frame %u: player cop index %u; finished: cops", static_cast<unsigned>(ps2::frame_count()),
                     ps2::ld32(mgr() + kPlayerCopIndex));
        for (int i = 0; i < g_num; ++i) std::fprintf(stderr, " %d:%u", g_cops[i].player + 1, finish_reason(g_cops[i].car));
        std::fprintf(stderr, ", human racers");
        for (int i = 0; i < g_num_racers; ++i) std::fprintf(stderr, " %u", finish_reason(g_racers[i]));
        std::fprintf(stderr, "\n");
    }
    return true;
}

// (the lead's crash, 2026-11-19) CreatePullover / EndPullover are not called from here (run): an arrest by player 3 came
// back from the nested call with another stack (sp / s0..s6 not the caller's: the guest unwound inside it) and the game
// jumped to garbage. Their handlers set the state (the player cop index, the arrests shown) and let the game's code run
// in its own context; the next handler (or BeACopThink, every frame) puts it back (settle), and runs the cops' end
struct Pending {
    bool index_set = false, arrests_set = false, finish = false;
    std::uint32_t index = 0, arrests_kept = 0, arrests_shown = 0;
};
Pending g_pending;
void settle(ps2::Cpu &c) {
    const std::uint32_t m = mgr();
    if (!m || (!g_pending.index_set && !g_pending.arrests_set && !g_pending.finish)) return;
    const Pending p = g_pending;
    g_pending = Pending{};
    if (p.index_set) ps2::st32(m + kPlayerCopIndex, p.index);
    if (p.arrests_set)  // the game's own count back, with what its code added meanwhile
        ps2::st32(m + kArrestsMade, p.arrests_kept + (ps2::ld32(m + kArrestsMade) - p.arrests_shown));
    if (p.finish) finish_with_first(c);
}
// the player cop index slot (-1: unchanged) until settled (the game's own value kept from the first change)
void defer_index(int slot) {
    const std::uint32_t m = mgr();
    if (!m || slot < 0) return;
    if (!g_pending.index_set) g_pending.index_set = true, g_pending.index = ps2::ld32(m + kPlayerCopIndex);
    ps2::st32(m + kPlayerCopIndex, static_cast<std::uint32_t>(slot));
}
void defer_arrests() {
    const std::uint32_t m = mgr();
    if (!m) return;
    if (!g_pending.arrests_set) g_pending.arrests_set = true, g_pending.arrests_kept = ps2::ld32(m + kArrestsMade);
    g_pending.arrests_shown = caught();
    ps2::st32(m + kArrestsMade, g_pending.arrests_shown);
}

// tCopManager::CreatePullover(tCopManager *, tPursuit *, Car *chased, bool ticket): the arrest's NIS, busted text and score
// go to the pursuing cop's player (remembered for the pullover's end); a human cop's own car (spikes) its own
bool create_pullover(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    const std::uint32_t pursuit = c.r[5].w[0], chased = c.r[6].w[0];
    const Cop *by = cop_of_car(chased);
    if (!by) by = cop_of_pursuit(pursuit);
    const std::int16_t index = chased ? static_cast<std::int16_t>(ps2::ld16(chased + kCarIndex)) : -1;
    if (index >= 0 && index < 64) g_owner[index] = by ? by->slot : -1;
    defer_arrests();
    defer_index(by ? by->slot : -1);
    return false;  // the game's, with them
}

// tCopManager::MonitorSpikeBelts(tCopManager *): a car on a spike strip, its first tire blown (Car::TriggerTireBlowOut
// in its loop over the cars): in Be A Cop the player cop's own car is pulled over (CreatePullover, "blew your tires"), a
// pursued racer's scores "blew their tires" for the player cop: for a human cop's car its own cop is the player cop
// (the index set at each blow out, for that car's code after it; the game's back after the call)
bool monitor_spike_belts(ps2::Cpu &c) {  // (the game's, in its own context: settled first)
    if (native::lan_stream::monitor_spike_belts(c)) return true;  // (a streamed network race: run with the puppets left out - lan_stream.cpp)
    if (g_reentry || !active()) return false;
    settle(c);
    return false;
}
bool trigger_tire_blow_out(ps2::Cpu &c) {  // Car::TriggerTireBlowOut(Car *, int): the game's, the car's cop the player cop
    if (!active()) return false;
    if (const Cop *self = cop_of_car(c.r[4].w[0])) defer_index(self->slot);
    else if (g_pending.index_set && mgr()) ps2::st32(mgr() + kPlayerCopIndex, g_pending.index);  // another car's: the game's cop
    return false;
}

// tCopManager::EndPullover(tCopManager *, int car index): the arrest counted (the cops' shared nBeACopNumArrestsMade), the
// arresting cop's siren / lights off and its timer / damage reset: the cop who made the pullover
// (the lead, 2026-11-19: the cops won with player 4 free) the release's EndPullover, on an arrest of a human racer: that
// car finished BE_THE_COP_LOST, then at once the player cop's car BE_THE_COP_WON, PlayBeACopFinishSpeech and
// StartScore(QUOTA_FILLED) (2 players: the one racer caught; the beta has no such step). With more human racers that step
// is held while another one is still racing (g_hold); the last one's arrest is the game's step as it is
bool end_pullover(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    const std::uint32_t index = c.r[5].w[0];
    const std::uint32_t arrested = index < 64 ? car_at(static_cast<std::int32_t>(index)) : 0u;
    g_hold = is_racer_car(arrested) && free_racer(arrested) != 0;
    g_held = false;
    const int owner = index < 64 ? g_owner[index] : -1;
    if (index < 64) g_owner[index] = -1;
    defer_arrests();
    defer_index(owner);
    g_pending.finish = true;
    return false;  // the game's, with them
}

// tCopManager::MonitorImpact(tCopManager *, Car *, float mag, bool): in Be A Cop the player cop's hits on its chased car
// damage it (fCarDamage): each human cop's hits on its own chase
bool monitor_impact(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    const std::uint32_t car = c.r[5].w[0];
    const Cop *self = cop_of_car(car);
    for (int i = 0; !self && i < g_num; ++i) {
        const std::uint32_t pursuit = ps2::ld32(g_cops[i].cop);
        if (pursuit && ps2::ld32(pursuit + kPursuitChasedCar) == car) self = &g_cops[i];
    }
    if (!self) return false;
    return run(c, game::tCopManager_MonitorImpact_hook, self->slot);
}

// Player::SetInputMode / RerouteJoyEvent / RacingJoyHandler (Player *, ...): a cop player's with its cop (not nested: R1 /
// L1's roadblock / chopper request samples wait on the IOP)
bool with_players_cop(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    settle(c);
    if (const Cop *self = cop_of_player(c.r[4].w[0])) defer_index(self->slot);
    return false;
}
bool set_input_mode(ps2::Cpu &c) { return with_players_cop(c); }
bool reroute_joy_event(ps2::Cpu &c) { return with_players_cop(c); }
bool racing_joy_handler(ps2::Cpu &c) { return with_players_cop(c); }

// RealDriver::JoyHandler_HonkHorn(JoystickPort, JoyEvent, uint8 param, void *that): in Be A Cop the circle (the horn) of a
// cop car calls tCopManager::BeACopToggleSirenAndLights, the player cop's siren / chase target: the driver's own cop (its
// car: RealDriver +0x230, both builds)
bool honk_horn(ps2::Cpu &c) {
    if (g_reentry || !active() || !c.r[7].w[0]) return false;
    const Cop *self = cop_of_car(ps2::ld32(c.r[7].w[0] + 0x230u));
    if (!self) return false;
    settle(c);
    defer_index(self->slot);
    return false;  // the game's (not nested: the chase target's "request failed" sample waits on the IOP: it froze)
}

// PlayBeACopFinishSpeech(int players, bool out of time, int winner, int arrests): not with the held win
bool finish_speech(ps2::Cpu &) { return active() && g_held; }

// Race::FinishCar(Race *, int i, int nRank, bool, eRaceFinishReason): EndPullover's cops' win held (end_pullover); a log
// of each car finished (which player's, the reason, the caller, the arrests count)
bool finish_car(ps2::Cpu &c) {
    if (native::lan_stream::finish_car(c)) return true;  // (a streamed network race: lan_stream.cpp)
    if (!active()) return false;
    if (g_hold && c.r[8].w[0] == kCopWon) {
        g_held = true;
        std::fprintf(stderr, "[cops4] frame %u: the cops' win held: a human racer still racing\n", static_cast<unsigned>(ps2::frame_count()));
        return true;
    }
    const std::uint32_t race = c.r[4].w[0], i = c.r[5].w[0];
    const std::uint32_t racing_car = race && i < 64 ? ps2::ld32(race + (native::modern_memory::limits_on() ? 0x12C0u : 0x624u) + 4u * i) : 0u;  // Race::pRacingCars[] (+0x624; raised limits +0x12C0)
    const std::uint32_t car = racing_car ? ps2::ld32(racing_car) : 0u;  // RacingCar::pCar +0
    int who = 0;
    for (int n = 0; n < kPlayers && car; ++n)
        if (car_of_player(n) == car) who = n + 1;
    std::fprintf(stderr, "[cops4] frame %u: Race::FinishCar racing car %u (player %d) reason %u, called from %08X; arrests %u, racing cars %u\n",
                 static_cast<unsigned>(ps2::frame_count()), i, who, c.r[8].w[0], c.r[31].w[0], mgr() ? ps2::ld32(mgr() + kArrestsMade) : 0u,
                 race ? ps2::ld32(race + kRaceNumRacingCars) : 0u);
    return false;
}

// void Race::Init(Race *, eRaceStage) (after InitCars: the cops made): in Be A Cop with two players it builds the race's
// TimeAroundTrackTable (the cop's time: 1.5 x its TotalTimeAroundTrack per lap, BeACopThink) for the racer's car class,
// RacingCarTable[1]'s (player 2's car); with players 3 / 4 that entry is another car (the table's order): the table built
// again (its constructor: computed only, nothing allocated) for the first human racer's car class (none: the game's)
bool race_init(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    const std::uint32_t race = c.r[4].w[0];
    run(c, game::Race_Init_hook, -1);
    const std::uint32_t racer = g_num_racers > 0 ? g_racers[0] : 0u, table = race ? ps2::ld32(race + kRaceTimeAroundTrack) : 0u;
    const std::uint32_t info = racer ? ps2::ld32(racer + kCarTypeInfo) : 0u;
    if (table && info) {
        const std::int32_t cls = static_cast<std::int8_t>(ps2::ld8(info + kCarClass));
        call(c, game::TimeAroundTrackTable_ctor, {table, static_cast<std::uint32_t>(cls)});
        std::fprintf(stderr, "[cops4] the cops' time from the first human racer's car class %d (racing cars %u, cars %d)\n", cls,
                     ps2::ld32(race + kRaceNumRacingCars), num_cars());
    }
    return true;
}

// RealDriver::JoyHandler_ResetCar(JoystickPort, JoyEvent, uint8, void *that): a cop's reset faces its chase
// (tCopManager::GetResetDirection, the player cop's): a human cop's car with its cop
bool reset_car(ps2::Cpu &c) {
    if (g_reentry || !active() || !c.r[7].w[0]) return false;
    const Cop *self = cop_of_car(ps2::ld32(c.r[7].w[0] + 0x230u));
    if (!self) return false;
    return run(c, game::RealDriver_JoyHandler_ResetCar_hook, self->slot);
}

// uint32 Player::DetermineHudFeatures(Player *): in Be A Cop the game picks the HUD by PlayerNumber (two players: 0 the
// cop's, its time / arrests / roadblock and chopper icons; 1 the racer's, with the cop's time too) and NumPlayers == 2;
// with 3 / 4 players (and two whose roles are not the game's: becop_roles::custom()): run as the game's two-player Be A
// Cop (NumPlayers 2), each player as number 0 (a cop, with its own cop) or 1 (a racer). Races: the game's (the lead's
// approved HUDs).
bool hud_number(std::uint32_t p) { return !cop_of_player(p); }  // (0 a cop, 1 a racer)
bool determine_hud_features(ps2::Cpu &c) {
    const std::uint32_t p = c.r[4].w[0];
    const std::uint32_t players = ps2::ld32(game::Player_NumPlayers);
    if (!g_reentry && p && players > 2u && ps2::ld32(kBeACop) == 0 && native::players::moved()) {
        // (2026-12-22) a race of 3-4 players: the game asks NumPlayers for exactly 2 and gave them the one-player HUD's TRACKER_1 .. 7 (0x100000: the AI racers'
        // icons, Player::pFlailerTracker[7]); the split screen's HUD screens have none, so RenderHud worked on null objects - unseen up to 7 AI racers, past the
        // array's end from the 8th on: any race over 8 cars hung at its first HUD (in ~FlailerStrip; LAN play's "9-car stop"). Off, as for the game's two players
        run(c, game::Player_DetermineHudFeatures_hook, -1);
        c.r[2].sd[0] = static_cast<std::int32_t>(c.r[2].w[0] & ~0x100000u);
        return true;
    }
    if (g_reentry || !p || ps2::ld32(kBeACop) == 0 || players < 2u || !native::players::moved() || !active()) return false;
    const std::uint32_t number = ps2::ld32(p + 0x10u);
    const Cop *self = cop_of_player(p);
    ps2::st32(game::Player_NumPlayers, 2u);
    ps2::st32(p + 0x10u, hud_number(p) ? 1u : 0u);
    run(c, game::Player_DetermineHudFeatures_hook, self ? self->slot : g_cops[0].slot);
    ps2::st32(p + 0x10u, number);
    ps2::st32(game::Player_NumPlayers, players);
    // NFS_COPS4_HUD_LOG=1: each player's features when they change
    static const bool log = [] { const char *e = std::getenv("NFS_COPS4_HUD_LOG"); return e && *e == '1'; }();
    static std::uint32_t said[kPlayers] = {~0u, ~0u, ~0u, ~0u};
    if (log && number < static_cast<std::uint32_t>(kPlayers) && said[number] != c.r[2].w[0]) {
        said[number] = c.r[2].w[0];
        std::fprintf(stderr, "[cops4] frame %u: player %u (%s, as number %u) HUD features %08X\n", static_cast<unsigned>(ps2::frame_count()), number + 1,
                     self ? "cop" : "racer", self ? 0u : 1u, c.r[2].w[0]);
    }
    return true;
}

// void Player::SetHudFeatures(Player *, uint32 features): the cop's HUD objects (its roadblock / chopper icons, the chased
// car's damage lights) are looked up for PlayerNumber 0 only, the racer's for the others: each player as number 0 (a cop)
// or 1 (a racer) (NumPlayers as it is: its screens are hud4's)
bool set_hud_features(ps2::Cpu &c) {
    const std::uint32_t p = c.r[4].w[0];
    if (g_reentry || !p || ps2::ld32(kBeACop) == 0 || ps2::ld32(game::Player_NumPlayers) < 2u || !native::players::moved() || !active()) return false;
    const std::uint32_t number = ps2::ld32(p + 0x10u), as = hud_number(p) ? 1u : 0u;
    if (number == as) return false;
    ps2::st32(p + 0x10u, as);
    run(c, game::Player_SetHudFeatures_hook, -1);
    ps2::st32(p + 0x10u, number);
    return true;
}

}  // namespace

// for hud4.cpp (its Player::RenderHud handler): a cop player's HUD drawn with its cop (not nested: the busted overlay's
// HUD came back with another stack): the game's, the index set
bool render_hud(ps2::Cpu &c) {
    if (g_reentry || !active()) return false;
    settle(c);
    if (const Cop *self = cop_of_player(c.r[4].w[0])) defer_index(self->slot);
    return false;
}

// for hud4.cpp: the player cop index while player n's HUD / track map is drawn (-1: the game's)
int slot_for_player(int n) {
    if (!active()) return -1;
    for (int i = 0; i < g_num; ++i)
        if (g_cops[i].player == n) return g_cops[i].slot;
    return -1;
}

bool hold_score(std::uint32_t event) { return event == 27u && active() && g_held; }  // QUOTA_FILLED

bool is_cop(int n) { return native::becop_roles::is_cop(n); }

// for hud4.cpp: around a call made for player n (its HUD, its track map)
Scope::Scope(int n) {
    const int slot = slot_for_player(n);
    if (slot < 0) return;
    mgr_ = mgr();
    old_ = ps2::ld32(mgr_ + kPlayerCopIndex);
    ps2::st32(mgr_ + kPlayerCopIndex, static_cast<std::uint32_t>(slot));
}
Scope::~Scope() {
    if (mgr_) ps2::st32(mgr_ + kPlayerCopIndex, old_);
}

}  // namespace native::cops4

NFS_NATIVE(game::AddCopCarToRace_hook, "AddCopCarToRace", native::cops4::add_cop_car_to_race);
NFS_NATIVE(game::tPlayerCop_Think_hook, "tPlayerCop::Think", native::cops4::player_cop_think);
NFS_NATIVE(game::tPlayerCop_ChangeChaseTarget_hook, "tPlayerCop::ChangeChaseTarget", native::cops4::change_chase_target);
NFS_NATIVE(game::tPlayerCop_SelectCarToChase_hook, "tPlayerCop::SelectCarToChase", native::cops4::select_car_to_chase);
NFS_NATIVE(game::tCopManager_RequestPursuit_hook, "tCopManager::RequestPursuit", native::cops4::request_pursuit);
NFS_NATIVE(game::tCopManager_BeACopThink_hook, "tCopManager::BeACopThink", native::cops4::be_a_cop_think);
NFS_NATIVE(game::tPursuit_IsChasedCarStoppable_hook, "tPursuit::IsChasedCarStoppable", native::cops4::is_chased_car_stoppable);
NFS_NATIVE(game::tAICop_IsValidPursuitTarget_hook, "tAICop::IsValidPursuitTarget", native::cops4::is_valid_pursuit_target);
NFS_NATIVE(game::Player_SetInputMode_hook, "Player::SetInputMode", native::cops4::set_input_mode);
NFS_NATIVE(game::Player_RerouteJoyEvent_hook, "Player::RerouteJoyEvent", native::cops4::reroute_joy_event);
NFS_NATIVE(game::RealDriver_JoyHandler_HonkHorn_hook, "RealDriver::JoyHandler_HonkHorn", native::cops4::honk_horn);
NFS_NATIVE(game::Player_DetermineHudFeatures_hook, "Player::DetermineHudFeatures", native::cops4::determine_hud_features);
NFS_NATIVE(game::tCopManager_CreatePullover_hook, "tCopManager::CreatePullover", native::cops4::create_pullover);
NFS_NATIVE(game::tCopManager_EndPullover_hook, "tCopManager::EndPullover", native::cops4::end_pullover);
NFS_NATIVE(game::tCopManager_MonitorImpact_hook, "tCopManager::MonitorImpact", native::cops4::monitor_impact);
NFS_NATIVE(game::RealDriver_JoyHandler_ResetCar_hook, "RealDriver::JoyHandler_ResetCar", native::cops4::reset_car);
NFS_NATIVE(game::Player_SetHudFeatures_hook, "Player::SetHudFeatures", native::cops4::set_hud_features);
NFS_NATIVE(game::Race_Init_hook, "Race::Init", native::cops4::race_init);
NFS_NATIVE(game::tCopManager_MonitorSpikeBelts_hook, "tCopManager::MonitorSpikeBelts", native::cops4::monitor_spike_belts);
NFS_NATIVE(game::Car_TriggerTireBlowOut_hook, "Car::TriggerTireBlowOut", native::cops4::trigger_tire_blow_out);
NFS_NATIVE(game::Player_RacingJoyHandler_hook, "Player::RacingJoyHandler", native::cops4::racing_joy_handler);
NFS_NATIVE(game::Race_FinishCar_Index_hook, "Race::FinishCar", native::cops4::finish_car);
NFS_NATIVE(game::PlayBeACopFinishSpeech_hook, "PlayBeACopFinishSpeech", native::cops4::finish_speech);
