// Network play by streamed cars (LAN_PLAY_PLAN.md "Streamed cars"; the lead, 2026-12-21: "treat each device added as the AI for another device ...
// keep the AI logic/catchup/handling code empty and just stream the position/collision/interaction in realtime"; "the physics and basically
// everything else related to AI will need to be stripped out in place of network streaming ... The other actual AI cars will still be the same").
//
// Each device runs the game's own ONE-player race. Every other player's car is one of the race's AI racers on this device - a puppet:
//   - its driver (the race's DriverInfo) gets that player's car type and that player's grid place (drivers(), after the game's SetupCarsForRace);
//   - the game's AI never thinks for it (modern_memory.cpp ai_think asks puppet()) and it has no mover of its own (Car::SetMovementMode NO_MOVEMENT:
//     the car stays where its Car::State says);
//   - each picture its Car::State is the newest one its owner's device sent (ps2::net_get; the pointers at the State's head stay this device's), moved
//     on by its velocity for the state's age.
// This device's own car is real (the player's pad, the game's physics); its State goes out each picture (ps2::net_send, kind 0).
// Stage 1 (2026-12-21): players only - no traffic, no cops, no AI racers beside the players; a hit is worked out by each device for its own car
// against the puppet as it stands. NFS_LAN_STREAM=1 on every device switches it on (lan_menu.cpp begin_race); NFS_LAN_PREDICT=0: no moving on by age.
#include "lan_stream.hpp"
#include "lan_state.hpp"
#include "ghost.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace native::lan_stream {

namespace {

constexpr int kPlayers = 16;
// Car: MyDriver +0x14, TheMovementMode +0x24, State +0x40 (CarState 0x410: pCarInfo +0, pTopologyCoordinate +4 - this device's own, never sent;
// GeometryPosition +0x10, Position +0x20, Velocity +0x30, BodyMatrix +0x50 (its place: the fourth row, +0x80)); DriverInfo 0x18: UniqueDriverNumber +1,
// StartingPosition +4 (1 ..), DriverType +8 (1 player, 2 AI racer), CurrentRideInfo +0xC
constexpr std::uint32_t kCarDriver = 0x14u, kCarMovement = 0x24u, kCarState = 0x40u, kStateSize = 0x410u, kStateOwn = 0x10u;
constexpr std::uint32_t kDriverSize = 0x18u, kDriverPlayer = 1u, kDriverRacer = 2u;
constexpr int kKindCar = 0, kKindReady = 1, kKindFinish = 2, kKindHit = 3, kKindTraffic = 8;  // (8 .. 13: this device's six traffic cars)
// Traffic (STREAM_WORLD_NOTES.md): the game's six traffic cars are drivers 50 .. 55 (DriverType 3) - this device's own, driven by the game here and
// sent to the others; the other devices' are six more cars each behind them (drivers 56 ..: device slot x 6 + its index), puppets fed by their owners.
// A puppet not in use is parked: Car::bPoofed (a word, +0x870 in the release; +0x868 beta) 1, RenderingEnabled (+0x4A8) 0, its body's collisions off.
constexpr int kTraffic = 6, kTrafficFirst = 50, kTrafficPuppets = 56;
// Police: each device runs the game's police for its own player (DriverType 4 / 5: the world's car table from CopCarPos to TrafficCarPos) and sends
// the ones out in the world (kinds 14 ..); the others show them in spare cars made as TRAFFIC-typed drivers with the police car's ride (so the
// game's cop manager never knows them: no logic of this device's police touches them), puppets as the traffic's. A device's puppets are numbered
// 56 + slot x 10 + j: j 0 .. 5 its traffic, 6 .. 9 its police cars.
constexpr int kCops = 4, kStride = kTraffic + kCops, kKindCop = 14;
// The car table holds 64 cars: no room for every other device's ten. There are kSlots sets of ten puppets, each lent to one other device - with more
// devices than sets, to the kSlots whose players are nearest this device's player (looked at once a second; a set changes hands only when its
// device is no longer among the nearest).
constexpr int kSlots = 4;
// The profile's name (Fred.FrontendPlayers[0].mPlayerSettings.PlayerName, 12 chars: Fred +0x10738 +0x644 +0x14, both builds) and the race's copy of
// it (Player's PlayerSettings.PlayerName: Player +0x34 in the release - seen in memory 2026-12-22; +0x30 in the beta: the HUD's row for this
// device's player reads that one, not DriverInfo::GetName).
constexpr std::uint32_t kProfileName = game::Fred + 0x10738u + 0x644u + 0x14u, kFrontendPlayer = 0x6D0u;  // (the second player's: a FrontendPlayer on)
int slots() {  // (tests: NFS_LAN_SLOTS=<1 .. 4> - fewer sets, so three games on one machine show the lending)
    static const int n = [] { const char *v = std::getenv("NFS_LAN_SLOTS"); return v ? std::clamp(std::atoi(v), 1, kSlots) : kSlots; }();
    return n;
}
// Things that happen once (a spike strip laid, a roadblock's barrel put down ..) go as events: each device keeps its last 16 with a running number
// and sends them all every picture (kind 4), so one lost packet loses nothing; a receiver acts on the numbers it has not seen.
constexpr int kKindEvents = 4, kEvents = 12, kKindHeli = 18, kKindNames = 42, kKindOver = 43;  // (43: the host's race is over)
enum : std::uint8_t { kEvStrip = 1, kEvStripGone, kEvBarrel, kEvBarrelsPoof, kEvBarrelsGone, kEvRocket, kEvSmokeBomb, kEvSpikeBomb };
struct Event {
    std::uint32_t seq;
    std::uint8_t type, pad[3];
    float f[20];
    std::uint32_t a;
};
// The police helicopter (one Chopper a world, World +0x18; its picture a WorldObject at Chopper +4: Enabled +0xC, Matrix +0x20): each device sends
// its own's picture (kind 18); another device's is shown by a WorldObject of our own ("TRACK_HELICOPTER": no logic, no sound), moved each picture.
struct HeliPacket {
    std::uint8_t visible, pad[3];
    std::uint8_t matrix[64];
};
struct EventPacket {
    Event e[kEvents];
};
// (release Car offsets, STREAM_WORLD_NOTES.md) CopLights +0x808, TheSirenMode +0x838, BlownTireBits +0x84C
constexpr std::uint32_t kCarCopLights = 0x808u, kCarSiren = 0x838u, kCarBlownTires = 0x84Cu;
// a manager of our own for each of the other devices' roadblock barrel sets (tBarricadeManager, 0x40): in the reserve
constexpr int kBarrelSets = 16;
constexpr std::uint32_t kBarrelManagers = native::modern_memory::kStreamScratch + 0x200u;
constexpr std::uint32_t kDriverTraffic = 3u, kCarPoofed = 0x870u, kCarRendering = 0x4A8u;
struct TrafficPacket {
    std::uint32_t step;
    std::uint8_t index, live, skin, pad;
    std::uint8_t state[kStateSize - kStateOwn];
};
struct HitPacket {  // this device hit another's traffic car: its state after the hit, for its owner to go on from
    std::uint32_t count;
    std::uint8_t owner, index, pad[2];
    std::uint8_t state[kStateSize - kStateOwn];
};
// Race (pCurrentRace): NumRacingCars +0x18, pRacingCars[] +0x624 (the raised limits: +0x12C0); RacingCar 0xC0: pCar +0, NumLapsCompleted +9, FinishingOrder +0xC
// (1 ..), FinishReason +0x12 (0 racing, 1 normal), FinishedLapNumberExact +0x20, LapTimes[11] +0x88, RaceTime +0xB4, TopSpeed +0xB8, AverageSpeed +0xBC
constexpr std::uint32_t kRaceCount = 0x18u, kRcOrder = 0xCu, kRcReason = 0x12u, kRcTail = 0x88u, kRcTailSize = 0x38u;
constexpr double kHoldSeconds = 60.0;  // the finished player's race waits this long at most for the others still racing (by the clock: a windowless test's pictures are not 60 a second)

struct FinishPacket {
    std::uint8_t player, laps;
    std::int16_t reason;
    std::uint8_t tail[kRcTailSize];  // LapTimes, RaceTime, TopSpeed, AverageSpeed
};

#pragma pack(push, 1)
struct CarPacket {
    std::uint32_t step;   // the sender's count of pictures sent in this race
    std::uint8_t player, pad[3];
    std::uint8_t state[kStateSize - kStateOwn];
};
#pragma pack(pop)

struct State {
    bool set = false;       // a streamed race is set up (begin .. end)
    int me = 0, count = 0, humans = 0;  // (me: this device's first player; count: the players and, after them, the host's AI opponents)
    int dev[kPlayers] = {}, first[kPlayers] = {}, devices = 0, mydev = 0, nlocal = 1;  // each player's device, each device's first player; this device's players
    std::int16_t cars[kPlayers] = {};
    int number[kPlayers];   // each player's driver number in THIS device's race (-1000: not known yet)
    std::uint32_t step = 0, shown[kPlayers] = {};
    std::uint64_t applied = 0, stale = 0, none = 0, sent = 0, hits = 0, packed = 0;
    std::uint32_t seed = 0, hit_count = 0, hit_seen[kPlayers] = {};
    std::uint64_t traffic_shown = 0, traffic_hits = 0, traffic_hit_here = 0;
    bool tplain[kPlayers * kStride] = {}, tparked[kPlayers * kStride] = {};
    Event events[kEvents] = {};
    std::uint32_t ev_seq = 0, ev_seen[kPlayers] = {};
    std::uint64_t ev_applied = 0;
    bool applying = false, monitoring = false;  // an event of another device's is being acted on (our own hooks stay quiet); the spike belts' check runs
    std::uint32_t heli[kPlayers] = {}, heli_world = 0;
    std::uint64_t heli_shown = 0;
    struct BarrelSet { bool used; int device; std::uint32_t key; float x, y; } barrels[kBarrelSets] = {};
    std::uint32_t made[kSlots * kStride] = {}, made_world = 0;
    bool made_tried = false;  // puppet cars made here: the game placed none (a short lap)
    std::uint8_t profile[2][12] = {};
    std::uint8_t extra[2][0x30] = {};  // players.cpp's side table (this device's players 3 / 4: their settings) as the race began
    bool extra_set = false;  // the profile's name as the race began (this player's own HUD row shows the lobby's name instead)
    int owner[kSlots] = {-1, -1, -1, -1};  // the device each set of puppets shows now (-1: none)
    int ntraffic = 0, ncops = 0;
    std::uint64_t cops_shown = 0;
    bool teleporting = false;
    bool paused[kPlayers] = {}, ghost[kPlayers] = {};  // a player is in its pause menu; its car is passed through here (paused or its device gone)
    bool told[kPlayers] = {};
    bool host_over = false;  // the host's race has ended (its AI opponents still racing get no finish from it any more)
    bool finishing = false, released = false;  // our own FinishCar for a puppet is running; the race's end is no longer held
    unsigned held = 0;                          // pictures since this device's player finished
    std::chrono::steady_clock::time_point finished_at{};
    bool ready = false, go = false, posting = false;  // the start: this player has pressed; every device has; our own RC_SKIP is being posted
    bool plain[kPlayers] = {};  // the puppet has been stripped once
    double age_sum = 0, age_worst = 0;
};
State g;
std::uint8_t g_round = 0;  // the race's round (the host's restarts; see "The race's round" below)
bool g_restart = false;

float rdf(std::uint32_t at) {
    const std::uint32_t v = ps2::ld32(at);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
void wrf(std::uint32_t at, float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    ps2::st32(at, v);
}
// A car's state on the wire (2026-12-22: "smaller packets"). The whole Car::State from +0x10 is 0x400 bytes; packed it is 626: the vectors without
// their fourth word, the matrices without their fourth column (0 0 0 1 - checked), the wheels' and brakes' eight matrices (pictures only) as
// 16-bit floats - their place either as it is (small: the car's own axes) or as its distance from the car's Position. Everything a hit or the
// collision reads (places, velocities, the body's matrix, the scalars) goes whole. A state that does not fit the pattern goes unpacked (0x400).
constexpr int kPacked = 2 + 72 + 48 + 192 + 48 + 260 + 4, kUnpacked = static_cast<int>(kStateSize - kStateOwn);
std::uint16_t half_of(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    const int e = static_cast<int>((x >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) {
        if (e < -10) return static_cast<std::uint16_t>(sign);
        m = (m | 0x800000u) >> (1 - e);
        return static_cast<std::uint16_t>(sign | ((m + 0x1000u) >> 13));
    }
    if (e >= 31) return static_cast<std::uint16_t>(sign | 0x7BFFu);  // (callers keep values small: never here)
    return static_cast<std::uint16_t>((sign | (static_cast<std::uint32_t>(e) << 10) | (m >> 13)) + ((m & 0x1000u) ? 1u : 0u));
}
float float_of(std::uint16_t h) {
    const std::uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    std::uint32_t x;
    if (e == 0) {
        if (m == 0) x = sign;
        else {
            int k = 0;
            std::uint32_t mm = m;
            while (!(mm & 0x400u)) mm <<= 1, ++k;
            x = sign | (static_cast<std::uint32_t>(127 - 15 + 1 - k) << 23) | ((mm & 0x3FFu) << 13);
        }
    } else x = sign | ((e + 127 - 15) << 23) | (m << 13);
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}
constexpr std::uint32_t kVectors[6] = {0x10u, 0x20u, 0x30u, 0x40u, 0x90u, 0xA0u};
bool plain_matrix(std::uint32_t m) { return !ps2::ld32(m + 0xCu) && !ps2::ld32(m + 0x1Cu) && !ps2::ld32(m + 0x2Cu) && ps2::ld32(m + 0x3Cu) == 0x3F800000u; }
// the state at `state` (a Car::State) into out (kUnpacked bytes of room): the bytes written
ps2::Cpu *g_cpu = nullptr;  // (the game thread's, for the calls into the game from the unpacking; set each picture)
bool small_on();
// a car's state as it goes to the others each step: the small one in a clocked race (NFS_LAN_SMALL=0: the whole packed one)
int pack_state(std::uint32_t state, std::uint8_t *out);
int pack_car(std::uint32_t state, std::uint8_t *out) { return small_on() ? native::lan_state::pack_small(state, out) : pack_state(state, out); }
int pack_state(std::uint32_t state, std::uint8_t *out) {
    static const bool whole = [] { const char *e = std::getenv("NFS_LAN_WHOLE"); return e && *e == '1'; }();  // (tests: never packed)
    bool fits = !whole && plain_matrix(state + 0x50u) && plain_matrix(state + 0x3C0u);
    std::uint16_t modes = 0;
    for (std::uint32_t i = 0; fits && i < 8u; ++i) {
        const std::uint32_t m = state + 0xB0u + i * 0x40u;
        fits = plain_matrix(m);
        bool near = true, small = true;
        for (std::uint32_t r = 0; r < 4u; ++r)
            for (std::uint32_t k = 0; k < 3u; ++k) {
                const float v = rdf(m + r * 16u + k * 4u);
                if (r < 3u) fits = fits && std::fabs(v) < 1000.0f;
                else small = small && std::fabs(v) < 30.0f, near = near && std::fabs(v - rdf(state + 0x20u + k * 4u)) < 30.0f;
            }
        fits = fits && (small || near);
        if (!small) modes |= static_cast<std::uint16_t>(1u << i);
    }
    if (!fits) {
        for (std::uint32_t b = kStateOwn; b < kStateSize; ++b) out[b - kStateOwn] = ps2::ld8(state + b);
        return kUnpacked;
    }
    std::uint8_t *q = out;
    const auto raw = [&](std::uint32_t at, std::uint32_t n) { for (std::uint32_t b = 0; b < n; ++b) *q++ = ps2::ld8(state + at + b); };
    const auto half = [&](float f) { const std::uint16_t h = half_of(f); std::memcpy(q, &h, 2), q += 2; };
    std::memcpy(q, &modes, 2), q += 2;
    for (const std::uint32_t v : kVectors) raw(v, 12u);
    for (std::uint32_t r = 0; r < 4u; ++r) raw(0x50u + r * 16u, 12u);
    for (std::uint32_t i = 0; i < 8u; ++i) {
        const std::uint32_t m = state + 0xB0u + i * 0x40u;
        for (std::uint32_t r = 0; r < 4u; ++r)
            for (std::uint32_t k = 0; k < 3u; ++k) half(rdf(m + r * 16u + k * 4u) - (r == 3u && (modes >> i & 1u) ? rdf(state + 0x20u + k * 4u) : 0.0f));
    }
    for (std::uint32_t r = 0; r < 4u; ++r) raw(0x3C0u + r * 16u, 12u);
    raw(0x2B0u, 260u), raw(0x400u, 4u);
    return static_cast<int>(q - out);
}
// a received state into the Car::State at `state`: false when its size is neither
bool unpack_state(std::uint32_t state, const std::uint8_t *in, int bytes) {
    // (the redesign's small state, native/lan_state.cpp: 92 bytes, the rest rebuilt here by the game's own CalculateWheelMatrices)
    if (bytes == native::lan_state::kSmall) return g_cpu && native::lan_state::unpack_small(*g_cpu, state - kCarState, state, in, bytes);
    if (bytes == kUnpacked) {
        for (std::uint32_t b = kStateOwn; b < kStateSize; ++b) ps2::st8(state + b, in[b - kStateOwn]);
        return true;
    }
    if (bytes != kPacked) return false;
    const std::uint8_t *q = in;
    const auto raw = [&](std::uint32_t at, std::uint32_t n) { for (std::uint32_t b = 0; b < n; ++b) ps2::st8(state + at + b, *q++); };
    const auto column = [&](std::uint32_t m) { ps2::st32(m + 0xCu, 0), ps2::st32(m + 0x1Cu, 0), ps2::st32(m + 0x2Cu, 0), ps2::st32(m + 0x3Cu, 0x3F800000u); };
    std::uint16_t modes;
    std::memcpy(&modes, q, 2), q += 2;
    for (const std::uint32_t v : kVectors) raw(v, 12u);
    for (std::uint32_t r = 0; r < 4u; ++r) raw(0x50u + r * 16u, 12u);
    column(state + 0x50u);
    for (std::uint32_t i = 0; i < 8u; ++i) {
        const std::uint32_t m = state + 0xB0u + i * 0x40u;
        for (std::uint32_t r = 0; r < 4u; ++r)
            for (std::uint32_t k = 0; k < 3u; ++k) {
                std::uint16_t h;
                std::memcpy(&h, q, 2), q += 2;
                wrf(m + r * 16u + k * 4u, float_of(h) + (r == 3u && (modes >> i & 1u) ? rdf(state + 0x20u + k * 4u) : 0.0f));
            }
        column(m);
    }
    for (std::uint32_t r = 0; r < 4u; ++r) raw(0x3C0u + r * 16u, 12u);
    column(state + 0x3C0u);
    raw(0x2B0u, 260u), raw(0x400u, 4u);
    return true;
}
std::uint32_t racing_cars(std::uint32_t race) { return race + (native::modern_memory::limits_on() ? 0x12C0u : 0x624u); }
int player_of(std::uint32_t car);
// the race's racing car of a player (0: none), its place in the race's list
std::uint32_t racing_car_of(int player, std::uint32_t *index = nullptr) {
    const std::uint32_t race = ps2::ld32(game::pCurrentRace);
    if (!race) return 0;
    const std::uint32_t n = std::min<std::uint32_t>(ps2::ld32(race + kRaceCount), 16u);
    for (std::uint32_t i = 0; i < n; ++i)
        if (const std::uint32_t rc = ps2::ld32(racing_cars(race) + 4u * i); rc && player_of(ps2::ld32(rc)) == player) {
            if (index) *index = i;
            return rc;
        }
    return 0;
}
bool finished(int player) {
    const std::uint32_t rc = racing_car_of(player);
    return rc && static_cast<std::int16_t>(ps2::ld32(rc + 0x10u) >> 16) != 0;
}
bool gone(int device) { return ps2::net_quiet_ms(device) > 5000.0; }
int player_of(std::uint32_t car) {
    const std::uint32_t driver = car ? ps2::ld32(car + kCarDriver) : 0u;
    if (!driver) return -1;
    const int number = static_cast<std::int8_t>(ps2::ld8(driver + 1));
    for (int k = 0; k < g.count; ++k)
        if (g.number[k] == number) return k;
    return -1;
}
// A device may bring two players (the game's own split-screen race there): players are numbered through the devices in order, a device's own are
// next to each other. Each of a device's players has its own kinds for its car and its finish.
std::uint32_t name_at(std::uint32_t j) { return kProfileName + j * kFrontendPlayer; }  // (the profile's name of this device's player 1 / 2)
// AI opponents (2026-12-22): the host's game drives them (its own AI racers, untouched); on every other device they are puppets fed by the host,
// as its players' cars are. They stand behind the players in every list (k >= humans), device 0's, with kinds of their own.
bool human(int k) { return k >= 0 && k < g.humans; }
bool local(int k) { return human(k) && g.dev[k] == g.mydev; }
bool owned(int k) { return local(k) || (k >= g.humans && k < g.count && g.mydev == 0); }  // its state and its finish are this device's to tell
int sub(int k) { return human(k) ? k - g.first[g.dev[k]] : 4 + (k - g.humans); }
int car_kind(int j) { return !j ? kKindCar : j < 4 ? 4 + j : 22 + (j - 4); }        // (5 .. 7; the AI: 22 .. 31)
int finish_kind(int j) { return !j ? kKindFinish : j < 4 ? 18 + j : 32 + (j - 4); }  // (19 .. 21; the AI: 32 .. 41)
bool away(int k) { return gone(g.dev[k]); }                  // the player's device is gone
bool locals_finished() {
    for (int k = 0; k < g.count; ++k)
        if (local(k) && !finished(k)) return false;
    return true;
}

}  // namespace

bool wanted() {
    static const bool v = [] { const char *e = std::getenv("NFS_LAN_STREAM"); return !(e && *e == '0'); }();  // (the default LAN race since 2026-12-22; NFS_LAN_STREAM=0: the step-locked one)
    return v;
}
bool on() { return g.set && ps2::net_on(); }
bool waiting() { return on() && g.ready && !g.go; }  // this player is ready at the start screens, another is not yet (hud4.cpp says so)

bool begin(const char *list, const std::int16_t *cars, const int *device, int count, int ai, int mydev, std::uint32_t seed) {
    g = State{};
    g_round = 0, g_restart = false;
    g.seed = seed;
    g.humans = std::clamp(count, 0, kPlayers), g.count = std::clamp(g.humans + std::clamp(ai, 0, 10), 0, kPlayers), g.mydev = mydev, g.nlocal = 0;
    for (int k = 0; k < kPlayers; ++k) g.cars[k] = k < g.count ? cars[k] : 0, g.number[k] = -1000;
    for (int k = 0; k < g.humans; ++k) {
        g.dev[k] = std::clamp(device[k], 0, kPlayers - 1);
        if (k == 0 || g.dev[k] != g.dev[k - 1]) g.first[g.dev[k]] = k;
        g.devices = std::max(g.devices, g.dev[k] + 1);
        if (g.dev[k] == mydev) ++g.nlocal;
    }
    g.me = g.first[mydev];
    const int me = g.me;
    if (!ps2::net_begin(list)) return false;
    g.set = true;
    for (std::uint32_t j = 0; j < 2u; ++j)
        for (std::uint32_t b = 0; b < 12u; ++b) g.profile[j][b] = ps2::ld8(name_at(j) + b);
    // the players' names (the lobby's, NFS_LAN_NAMES: a line each) into the game's memory: DriverInfo::GetName's answer for their cars (get_name)
    for (std::uint32_t b = 0; b < native::modern_memory::kStreamNamesSize; ++b) ps2::st8(native::modern_memory::kStreamNames + b, 0);
    if (const char *e = std::getenv("NFS_LAN_NAMES")) {
        int k = 0;
        std::uint32_t at = 0;
        for (const char *q = e; *q && k < kPlayers; ++q) {
            if (*q == '\n') ++k, at = 0;
            else if (at < 31u) ps2::st8(native::modern_memory::kStreamNames + static_cast<std::uint32_t>(k) * 32u + at++, static_cast<std::uint8_t>(*q));
        }
    }
    // this player's own name: the game copies the profile's into the race's Player as it loads (the Starting Grid and the HUD read that copy), so
    // the profile's holds the lobby's name for the load and gets its own back at the first picture of the race (frame) - no save runs in between
    for (std::uint32_t j = 0; j < static_cast<std::uint32_t>(std::min(g.nlocal, 2)); ++j)
        if (const std::uint32_t name = native::modern_memory::kStreamNames + (static_cast<std::uint32_t>(me) + j) * 32u, to = name_at(j); ps2::ld8(name) && g.profile[j][0]) {
            std::uint32_t b = 0;
            for (; b < 11u && ps2::ld8(name + b); ++b) ps2::st8(to + b, ps2::ld8(name + b));
            for (; b < 12u; ++b) ps2::st8(to + b, 0);
        }
    std::fprintf(stderr, "[stream] a streamed race: %d players on %d devices, this device's: player %d%s\n", g.humans, g.devices, g.me + 1, g.nlocal > 1 ? " and the next (split screen)" : "");
    return true;
}

void end() {
    if (!g.set) return;
    ps2::st32(game::g_DisableAutoReplay, 0u);
    std::fprintf(stderr, "[stream] over: %llu of this device's car states went packed (%d bytes for %d)\n", static_cast<unsigned long long>(g.packed), kPacked, kUnpacked);
    std::fprintf(stderr, "[stream] over: %llu states sent; the others' cars: %llu states shown (their age %.1f ms on average, %.1f at worst), %llu pictures on an old state, %llu before any; %llu hits on them here\n",
                 static_cast<unsigned long long>(g.sent), static_cast<unsigned long long>(g.applied), g.applied ? g.age_sum / static_cast<double>(g.applied) : 0.0, g.age_worst,
                 static_cast<unsigned long long>(g.stale), static_cast<unsigned long long>(g.none), static_cast<unsigned long long>(g.hits));
    if (g.extra_set)
        for (std::uint32_t j = 0; j < 2u; ++j)
            for (std::uint32_t b = 0; b < 0x30u; ++b) ps2::st8(native::players::settings(static_cast<int>(2u + j)) + b, g.extra[j][b]);
    for (std::uint32_t j = 0; j < 2u; ++j) {
        bool same = true;
        for (std::uint32_t b = 0; b < 12u; ++b) same = same && ps2::ld8(name_at(j) + b) == g.profile[j][b];
        if (!same) {  // (the race's name went back into the profile: the profile's own put back)
            for (std::uint32_t b = 0; b < 12u; ++b) ps2::st8(name_at(j) + b, g.profile[j][b]);
            std::fprintf(stderr, "[stream] the profile's name put back after the race\n");
        }
    }
    ps2::net_end();
    g.set = false;
}

// after the game's FrontendDatabase::SetupCarsForRace (frontend4.cpp): this device's race has one player and count - 1 AI racers. The player's
// driver takes this device's player's grid place; the AI racers, in the table's order, become the other players: their car, their grid place
void drivers(ps2::Cpu &c) {
    if (!g.set) return;
    const std::uint32_t table = ps2::ld32(game::TheRaceParameters + 0x304u);
    std::uint32_t count = ps2::ld32(game::TheRaceParameters + 0x308u);
    // The game's front end makes 7 AI racers at most. A race of more cars than that and this device's first two players: more AI racer drivers of
    // our own behind the table's last (copies of its last AI racer under numbers of their own; the reserve's table has the room).
    if (table == native::modern_memory::kDriverTable) {
        std::uint32_t racers = 0, last = 0;
        int highest = 99;
        for (std::uint32_t i = 0; i < count && i < 64u; ++i)
            if (const std::uint32_t d = table + i * kDriverSize; ps2::ld32(d + 8u) == kDriverRacer) ++racers, last = d, highest = std::max<int>(highest, static_cast<std::int8_t>(ps2::ld8(d + 1u)));
        const std::uint32_t wanted = static_cast<std::uint32_t>(g.count - std::min(g.nlocal, 2));
        const std::uint32_t before = racers;
        for (; last && racers < wanted && highest < 126 && count < native::modern_memory::kDriverTableEntries; ++racers) {
            const std::uint32_t d = table + count++ * kDriverSize;
            for (std::uint32_t b = 0; b < kDriverSize; ++b) ps2::st8(d + b, ps2::ld8(last + b));
            ps2::st8(d + 1u, static_cast<std::uint8_t>(++highest));
        }
        if (racers != before) {
            ps2::st32(game::TheRaceParameters + 0x308u, count);
            std::fprintf(stderr, "[stream] %u more AI racer drivers made here (the game's front end makes %u at most): %u cars in the race\n", racers - before, before, racers + static_cast<std::uint32_t>(std::min(g.nlocal, 2)));
        }
    }
    int next = 0, mine = 0, extras = 0;
    for (std::uint32_t i = 0; i < count && i < 64u; ++i) {
        const std::uint32_t d = table + i * kDriverSize, type = ps2::ld32(d + 8u);
        if (type == kDriverPlayer) {  // (this device's players 1 / 2: the game's own, driver numbers 0 / 1)
            const int k = g.me + static_cast<std::int8_t>(ps2::ld8(d + 1u));
            if (!local(k)) continue;
            g.number[k] = static_cast<std::int8_t>(ps2::ld8(d + 1u));
            ps2::st8(d + 4u, static_cast<std::uint8_t>(k + 1));
            ps2::st8(native::players::start_position(k - g.me), static_cast<std::uint8_t>(k + 1));  // PlayerStartPosition[]
            std::fprintf(stderr, "[stream] this device's player %d: driver number %d, grid place %d\n", k + 1, g.number[k], k + 1);
            ++mine;
            continue;
        }
        if (type != kDriverRacer) continue;
        // (this device's players 3 / 4: an AI racer each made a human driver numbered 2 / 3 - players.cpp before_init_cars makes its Player then)
        const bool extra = g.nlocal > 2 && extras < g.nlocal - 2;
        if (!extra)
            while (next < g.count && local(next)) ++next;
        const int kept = next;
        if (extra) next = g.me + 2 + extras;
        if (next >= g.count) continue;
        // (lan_menu.cpp: the car's type in the low 10 bits, its player's chosen skin above them - 0, and every AI opponent: the type's first)
        const std::uint32_t car = static_cast<std::uint32_t>(std::max<int>(g.cars[next], 0)) & 0x3FFu, chosen = (static_cast<std::uint32_t>(std::max<int>(g.cars[next], 0)) >> 10) & 0x1Fu;
        const std::uint32_t skin = chosen ? chosen : ps2::ld32(ps2::ld32(game::CarTypeInfoArray) + car * 0x560u + 0x554u);  // DefaultSkinNumber (as the AI racers' rides are made)
        if (extra) {
            // (its settings: this device's second player's, under its own lobby name - the side table's own are put back after the race)
            const std::uint32_t to = native::players::settings(2 + extras), name = native::modern_memory::kStreamNames + static_cast<std::uint32_t>(next) * 32u;
            if (!g.extra_set) {
                g.extra_set = true;
                for (std::uint32_t j = 0; j < 2u; ++j)
                    for (std::uint32_t b = 0; b < 0x30u; ++b) g.extra[j][b] = ps2::ld8(native::players::settings(static_cast<int>(2u + j)) + b);
            }
            for (std::uint32_t b = 0; b < 0x30u; ++b) ps2::st8(to + b, ps2::ld8(game::Fred + 0x10738u + kFrontendPlayer + 0x644u + b));  // (Fred.FrontendPlayers[1].mPlayerSettings: lan_menu.cpp set it for this race)
            for (std::uint32_t b = 0; b < 12u; ++b) ps2::st8(to + 0x14u + b, b < 11u && (b == 0 || ps2::ld8(name + b - 1u)) ? ps2::ld8(name + b) : 0);
            ps2::st8(d + 1u, static_cast<std::uint8_t>(2 + extras)), ps2::st8(d + 3u, static_cast<std::uint8_t>(-2)), ps2::st32(d + 8u, kDriverPlayer);
            ps2::st8(native::players::start_position(2 + extras), static_cast<std::uint8_t>(next + 1));
        }
        g.number[next] = static_cast<std::int8_t>(ps2::ld8(d + 1u));
        ps2::st8(d + 4u, static_cast<std::uint8_t>(next + 1));
        ps2::st32(d + 0xCu, car);
        ps2::st8(d + 0x10u, 0), ps2::st8(d + 0x11u, static_cast<std::uint8_t>(skin)), ps2::st8(d + 0x12u, 0), ps2::st8(d + 0x13u, 1);
        std::fprintf(stderr, "[stream] %s %d: %s number %d, car type %u, grid place %d\n", human(next) ? "player" : "AI opponent", next + 1, extra ? "this device's, a human driver" : owned(next) ? "this device's AI racer" : "the AI racer", g.number[next], car, next + 1);
        if (extra) ++extras, next = kept;
        else ++next;
    }
    // Traffic. The six traffic cars' types are picked by the game's global random (GenerateRandomRideInfo(&ride, USAGE_TRAFFIC 2, -1): six different
    // ones): picked again here from the race's seed, so every device has the same six (a Car's type cannot change later; the puppets are made per type)
    std::uint32_t traffic[kTraffic];
    int n = 0;
    for (std::uint32_t i = 0; i < count && i < 64u && n < kTraffic; ++i)
        if (ps2::ld32(table + i * kDriverSize + 8u) == kDriverTraffic) traffic[n++] = table + i * kDriverSize;
    if (n) {
        const std::uint32_t kept = ps2::ld32(game::bDefaultSeed), ride = native::modern_memory::kStreamScratch;
        ps2::st32(game::bDefaultSeed, g.seed ? g.seed : 0x12345678u);
        std::uint32_t types[kTraffic] = {};
        for (int i = 0; i < n; ++i) {
            for (int tries = 0; tries < 100; ++tries) {
                const ps2::Cpu saved = c;
                {
                    ps2::NoUnwind hold;
                    c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
                    c.r[4].sd[0] = static_cast<std::int32_t>(ride), c.r[5].sd[0] = 2, c.r[6].sd[0] = -1;
                    ps2::call(c, game::GenerateRandomRideInfo, 32);
                }
                c = saved;
                types[i] = ps2::ld32(ride);
                bool taken = false;
                for (int k = 0; k < i; ++k) taken = taken || types[k] == types[i];
                if (!taken) break;
            }
            for (std::uint32_t b = 0; b < 8u; ++b) ps2::st8(traffic[i] + 0xCu + b, ps2::ld8(ride + b));
        }
        ps2::st32(game::bDefaultSeed, kept);
        std::fprintf(stderr, "[stream] traffic: %d cars, types %u %u %u %u %u %u (from the race's seed: the same on every device)\n", n, types[0], types[1], types[2], types[3], types[4], types[5]);
        // the other devices' traffic: six more drivers each, behind the game's own (the table's end: the game's six keep traffic places 0 .. 5)
    }
    // the other devices' traffic and police: more TRAFFIC-typed drivers behind the game's own (the table's end: the game's six keep traffic places
    // 0 .. 5), made by the game's own World::AddTrafficCar; a police puppet has this device's police car's ride of the same place
    std::uint32_t cops[kCops];
    int nc = 0;
    for (std::uint32_t i = 0; i < count && i < 64u && nc < kCops; ++i)
        if (const std::uint32_t type = ps2::ld32(table + i * kDriverSize + 8u); type == 4u || type == 5u) cops[nc++] = table + i * kDriverSize;
    g.ntraffic = n, g.ncops = nc;
    std::uint32_t total = count;
    if (table == native::modern_memory::kDriverTable && (n || nc)) {
        for (int slot = 0; slot < kSlots; ++slot) g.owner[slot] = slot < g.devices - 1 && slot < slots() ? (slot < g.mydev ? slot : slot + 1) : -1;
        for (int slot = 0; slot < g.devices - 1 && slot < slots(); ++slot)
            for (int j = 0; j < kStride; ++j) {
                const std::uint32_t from = j < kTraffic ? (j < n ? traffic[j] : 0u) : (j - kTraffic < nc ? cops[j - kTraffic] : 0u);
                if (!from || total >= native::modern_memory::kDriverTableEntries || kTrafficPuppets + slot * kStride + j >= 100) continue;
                const std::uint32_t d = table + total++ * kDriverSize;
                for (std::uint32_t b = 0; b < kDriverSize; ++b) ps2::st8(d + b, ps2::ld8(from + b));
                ps2::st8(d + 1u, static_cast<std::uint8_t>(kTrafficPuppets + slot * kStride + j));
                ps2::st32(d + 8u, kDriverTraffic);
            }
        ps2::st32(game::TheRaceParameters + 0x308u, total);
        std::fprintf(stderr, "[stream] %u more cars for the other devices' traffic (%d each) and police (%d each: car type %u ..): %u drivers now\n", total - count, n, nc,
                     nc ? ps2::ld32(cops[0] + 0xCu) : 0u, total);
    }
}

// for the name tags and the half see-through cars (hud4.cpp, gt3_body.cpp): the players, this device's, a player's car, its state
int players() { return on() ? g.humans : 0; }
int mine() { return g.me; }
int locals() { return on() ? g.nlocal : 0; }
bool is_local(int player) { return on() && local(player); }
std::uint32_t car_of(int player) {
    const std::uint32_t rc = on() && player >= 0 && player < g.count ? racing_car_of(player) : 0u;
    return rc ? ps2::ld32(rc) : 0u;
}
bool paused(int player) { return on() && player >= 0 && player < g.count && g.paused[player]; }
bool lost(int player) { return on() && player >= 0 && player < g.count && !local(player) && away(player); }

// one of the other players' cars on this device: the game's AI does not think for it (modern_memory.cpp ai_think)
bool puppet(std::uint32_t car) {
    if (!on()) return false;
    const int k = player_of(car);
    return k >= 0 && !owned(k);
}

// DriverInfo::GetName(DriverInfo *) (beta 00186920 / release 00188770: its character's name - the position list, the start screens, the results):
// another player's car answers with that player's name
bool get_name(ps2::Cpu &c) {
    if (!on()) return false;
    const std::uint32_t driver = c.r[4].w[0];
    const int number = driver ? static_cast<std::int8_t>(ps2::ld8(driver + 1u)) : -1000;
    for (int k = 0; k < g.count; ++k)
        if (g.number[k] == number && ps2::ld8(native::modern_memory::kStreamNames + static_cast<std::uint32_t>(k) * 32u)) {
            c.r[2].sd[0] = static_cast<std::int32_t>(native::modern_memory::kStreamNames + static_cast<std::uint32_t>(k) * 32u);
            return true;
        }
    return false;
}

// The finish, the same on every device. A player's car is finished by ITS device (the game's own Race::FinishCar there, at its own line crossing);
// the others learn it by message (kind 2: the reason, the laps, the lap times, the race time, the speeds) and finish that car then with the
// owner's numbers. So on this device:
// - Race::FinishCar(Race *, int i, rank, poof, reason) (cops4.cpp's hook asks finish_car first) is skipped for another player's car unless it is
//   ours for a message (or the hold below is over: the game's own estimate for whoever is left);
// - Race::AreAllPlayersFinishedRacing (beta 00148E88 / release 001490B0) answers "no" while another player still races (a minute at most after
//   this player's finish; a device gone is not waited for): the results come when everyone is in, as in the game's two-player race;
// - Race::SimulateRaceFinish (beta 00148D40 / release 00148F68: the race's end) first orders the finished cars by their race times (the order the
//   messages came in is not the same on every device).
bool finish_car(ps2::Cpu &c) {
    if (!on() || g.finishing || g.released) return false;
    const std::uint32_t race = c.r[4].w[0], i = c.r[5].w[0];
    const std::uint32_t rc = race && i < 16u ? ps2::ld32(racing_cars(race) + 4u * i) : 0u;
    return rc && puppet(ps2::ld32(rc));
}
bool all_finished(ps2::Cpu &c) {
    if (!on() || g.released || !locals_finished()) return false;
    bool waiting = false;
    for (int k = 0; k < g.count; ++k) waiting = waiting || ((human(k) ? !local(k) : g.mydev != 0 && !g.host_over) && !away(k) && racing_car_of(k) && !finished(k));  // (the host's AI opponents: its word for their finish waited for too)
    if (!waiting || (g.held && std::chrono::duration<double>(std::chrono::steady_clock::now() - g.finished_at).count() > kHoldSeconds)) {
        g.released = true;
        for (int k = 0; k < g.count; ++k) {
            const std::uint32_t rc = racing_car_of(k);
            std::fprintf(stderr, "[stream] the race's end: player %d%s: racing car %08X, finish reason %d, its device quiet for %.0f ms\n", k + 1, owned(k) ? " (mine)" : "", rc,
                         rc ? static_cast<std::int16_t>(ps2::ld32(rc + 0x10u) >> 16) : 0, ps2::net_quiet_ms(g.dev[k]));
        }
        std::fprintf(stderr, "[stream] the race's end: %s\n", waiting ? "not every player is in after a minute: the rest by the game's estimate" : "every player has finished");
        return false;
    }
    c.r[2].sd[0] = 0;
    return true;
}
bool simulate_finish(ps2::Cpu &) {
    if (!on()) return false;
    struct Row { std::int32_t time; int player; std::uint32_t rc; } rows[kPlayers];
    int n = 0;
    for (int k = 0; k < g.count; ++k)
        if (const std::uint32_t rc = racing_car_of(k); rc && finished(k)) rows[n++] = {static_cast<std::int32_t>(ps2::ld32(rc + 0xB4u)), k, rc};
    std::sort(rows, rows + n, [](const Row &a, const Row &b) { return a.time != b.time ? a.time < b.time : a.player < b.player; });
    for (int i = 0; i < n; ++i) {
        ps2::st8(rows[i].rc + kRcOrder, static_cast<std::uint8_t>(i + 1));
        std::fprintf(stderr, "[stream] the results: place %d player %d, race time %.3f s\n", i + 1, rows[i].player + 1, static_cast<double>(rows[i].time) / 4000.0);
    }
    return false;
}

namespace {
void finish_frame(ps2::Cpu &c) {
    const std::uint32_t race = ps2::ld32(game::pCurrentRace);
    if (!race) return;
    // The host's race ends once every PLAYER is in (finished, arrested, gone); its AI opponents still on the road get the game's estimate. The others
    // waited for the host's word on those cars, which then never came (2026-12-22, the lead: the host arrested, "I had to press enter many times
    // for the macbook to realise the race is over" - 25 s, till the host had left): the host says that its race is over.
    if (g.mydev == 0) {
        if (g.released) {
            const std::uint8_t over = 1;
            ps2::net_send(kKindOver, &over, 1);
        }
    } else if (std::uint8_t over = 0; !g.host_over && ps2::net_get(0, kKindOver, &over, 1) == 1 && over == 1) {
        g.host_over = true;
        std::fprintf(stderr, "[stream] the host's race is over: its AI opponents still racing are not waited for\n");
    }
    // this device's player: finished - told to the others from then on
    for (int me = 0; me < g.count; ++me) {
        const std::uint32_t rc = owned(me) ? racing_car_of(me) : 0u;
        if (!rc || !finished(me)) continue;
        FinishPacket out{};
        out.player = static_cast<std::uint8_t>(me), out.laps = ps2::ld8(rc + 9u), out.reason = static_cast<std::int16_t>(ps2::ld32(rc + 0x10u) >> 16);
        for (std::uint32_t b = 0; b < kRcTailSize; ++b) out.tail[b] = ps2::ld8(rc + kRcTail + b);
        ps2::net_send(finish_kind(sub(me)), &out, static_cast<int>(sizeof out));
        if (!g.told[me]) g.told[me] = true, std::fprintf(stderr, "[stream] this device's player %d has finished: race time %.3f s\n", me + 1, static_cast<double>(static_cast<std::int32_t>(ps2::ld32(rc + 0xB4u))) / 4000.0);
    }
    if (locals_finished() && racing_car_of(g.me)) {  // (the wait for the others runs from this device's last player's finish)
        if (!g.held) g.finished_at = std::chrono::steady_clock::now();
        ++g.held;
    }
    // the others: finished by their devices' word
    for (int k = 0; k < g.count; ++k) {
        FinishPacket in{};
        std::uint32_t index = 0;
        const std::uint32_t rc = !owned(k) ? racing_car_of(k, &index) : 0u;
        if (!rc || finished(k) || ps2::net_get(g.dev[k], finish_kind(sub(k)), &in, static_cast<int>(sizeof in)) != static_cast<int>(sizeof in) || in.player != k || !in.reason) continue;
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            g.finishing = true;
            c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
            c.r[4].sd[0] = static_cast<std::int32_t>(race), c.r[5].sd[0] = static_cast<std::int32_t>(index), c.r[6].sd[0] = 0, c.r[7].sd[0] = 0, c.r[8].sd[0] = in.reason;
            ps2::call(c, game::Race_FinishCar_Index, 32);
            g.finishing = false;
        }
        c = saved;
        ps2::st8(rc + 9u, in.laps);
        for (std::uint32_t b = 0; b < kRcTailSize; ++b) ps2::st8(rc + kRcTail + b, in.tail[b]);
        std::fprintf(stderr, "[stream] player %d has finished: race time %.3f s (its device's)\n", k + 1, static_cast<double>(static_cast<std::int32_t>(ps2::ld32(rc + 0xB4u))) / 4000.0);
    }
}
}  // namespace

// The start together. RaceCoordinator::PostMessage(this, msg, param) (beta 00149550 / release 001496D8): the start screens' button and the pre-race
// camera's skip both post RC_SKIP (4): state 1 (the start screens) -> 2 (the pre-race camera) -> 3 (the countdown, 2.7 s of the world's clock).
// In a streamed race the player's own skip is not posted: at the start screens it marks this device ready (told to the others, kind 1), and when
// every device is ready each posts the skip itself (start_frame) - within a few ms of each other; the pre-race camera then runs its whole length
// (no skip: the same time on every device).
bool post_message(ps2::Cpu &c) {
    if (!on() || g.posting || c.r[5].w[0] != 4u) return false;
    const std::uint32_t state = ps2::ld32(c.r[4].w[0]);
    if (state != 1u && state != 2u) return false;
    if (state == 1u && !g.ready) g.ready = true, std::fprintf(stderr, "[stream] this player is ready (frame %llu)\n", static_cast<unsigned long long>(ps2::frame_count()));
    return true;
}

namespace {
void game_call2(ps2::Cpu &c, std::uint32_t fn, std::uint32_t a, std::uint32_t b) {
    const ps2::Cpu saved = c;
    {
        ps2::NoUnwind hold;
        c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
        c.r[4].sd[0] = static_cast<std::int32_t>(a), c.r[5].sd[0] = static_cast<std::int32_t>(b);
        ps2::call(c, fn, 32);
    }
    c = saved;
}
inline int kind_group(int kind) { return kind >= 22 && kind < 32 ? 1 : kind >= 8 && kind < 14 ? 2 : kind >= 14 && kind < 18 ? 3 : 0; }  // (the measure's groups: players, AI opponents, traffic, police)

// THE RACE CLOCK (the redesign, lan_redesign/DESIGN.md parts 1 - 3; 2026-12-22). One clock for the race: the host's steady clock, known on every
// device from the pings (ps2::net_clock_ms). The host names the moment the race starts (go_at, in the "ready" record); from it every device's game
// keeps its own race time `local` (ms: the sum of the steps its game has made) on the clock by the LENGTH of its step (race_step below, asked by
// PrepareRealTimestep's hook): a loop that took 2 or 3 fields is stepped by them, a game more than a field and a half behind takes a field more,
// and the rest (a screen at 59.94, the clocks' drift, a game a little slow) is followed by a tenth of it a step, 2 ms at most. Over a second apart (a pause, a long stop): the
// race time is set to the clock's, not caught up. A state then says WHEN it is (its owner's race time, 1/16 ms, in the record's `step`), and a
// device shows it moved on by its velocity for exactly the time since. NFS_LAN_CLOCK=0: no race clock - each device at its own pace, the newest
// state as it is (the ways tried before, a device's clock from its records' arrivals and the glide, are gone: lan_redesign/AGREE.md has their numbers).
struct Race {
    double go_at = 0, local = 0, rest = 0, period = 1000.0 / 60.0, last_now = 0;
    bool set = false;
    std::uint64_t steps = 0, long_steps = 0, again = 0;
    double off_sum = 0, off_worst = 0;
};
Race g_race;
// The race's round: the host's Restart makes a new one (its count goes with its car), and every other device then restarts by itself, the game's
// own way (the lead, 2026-12-22: "when the host restarts the others dont get restarted ... make it automatic"). The "ready" records carry it,
// so a record of the round before never starts this one.
// (g_round, g_restart: beside `g` above)
struct ReadyPacket { std::uint8_t ready = 0, round = 0, pad[6] = {}; double go_at = 0; };
bool clock_on() {
    static const bool use = [] { const char *e = std::getenv("NFS_LAN_CLOCK"); return !(e && *e == '0'); }();
    return use;
}
bool race_clocked() { return clock_on() && g_race.go_at != 0.0; }
bool small_on() {
    static const bool use = [] { const char *e = std::getenv("NFS_LAN_SMALL"); return !(e && *e == '0'); }();
    return use && race_clocked();
}
bool race_paused() {
    const std::uint32_t rc = ps2::ld32(game::pRaceCoordinator);
    return rc && ps2::ld32(rc) == 6u;
}
// this device's race time now, ms (its game's; while its game stands - the pause menu - the clock's)
double race_now() {
    if (!g_race.set || race_paused()) return ps2::net_clock_ms() - g_race.go_at;
    return g_race.local;
}
std::uint32_t race_stamp() { return static_cast<std::uint32_t>(static_cast<std::int64_t>(race_now() * 16.0)); }

// A car of another device for this picture (the bench's winner, lan_redesign/BENCH.md): `state` holds its newest state, made at `stamp`. It is
// moved on by its velocity for its true age (a quarter second at most), turned by its turn rate, and a new state is blended into over 33 ms
// from where the car was shown, on its shown velocity (projective velocity blending) - never jumped to, never behind.
struct Track {
    std::uint32_t state = 0, stamp = 0;
    bool any = false;
    double p0[3] = {}, v0[3] = {}, shown[3] = {}, vshown[3] = {}, t0 = 0, prev_t = 0, last[3] = {};
    std::uint64_t picture = 0, used = 0;
    int run = 0;
    double soft_until = 0;  // (after a hit worked out here: the way back to its owner's states over 150 ms)
};
Track g_tracks[96];
std::uint64_t g_track_uses = 0;
Track &track_of(std::uint32_t state) {
    Track *t = nullptr;
    for (Track &o : g_tracks)
        if (o.state == state) t = &o;
    if (!t) {
        for (Track &o : g_tracks)
            if (!t || o.used < t->used) t = &o;
        *t = Track{}, t->state = state;
    }
    t->used = ++g_track_uses;
    return *t;
}
double race_now();
// a puppet this device's own physics is moving for a moment (a hit here): where it is is where it is shown; its owner's states are gone back to softly
void track_local(std::uint32_t state) {
    Track &t = track_of(state);
    const double now = race_now();
    for (std::uint32_t a = 0; a < 3; ++a) t.last[a] = t.shown[a], t.shown[a] = rdf(state + 0x20u + 4u * a), t.vshown[a] = rdf(state + 0x30u + 4u * a);
    t.prev_t = now, t.picture = ps2::frame_count(), t.any = true, t.run = 0, t.soft_until = now + 300.0;
}
struct Measure { std::uint64_t n = 0, moves = 0, rough = 0, capped = 0, fresh = 0; double age = 0, age_worst = 0, uneven = 0, worst = 0; };
Measure g_measure[4];
void show_now(std::uint32_t state, std::uint32_t stamp, int kind) {
    static const double blend_set = [] { const char *e = std::getenv("NFS_LAN_BLEND"); return e && *e ? std::atof(e) : 33.0; }();  // (ms)
    Track *t = &track_of(state);
    const double now = race_now();
    const double blend = now < t->soft_until ? 150.0 : blend_set;
    const double age = static_cast<double>(static_cast<std::int32_t>(static_cast<std::uint32_t>(static_cast<std::int64_t>(now * 16.0)) - stamp)) / 16.0;
    // (how far its velocity carries it: the whole age up to a quarter second; over that - its link stands - it slows evenly to a stop by one
    // second of age, 62 % of a second's way, and stays there until a state comes: no dead stop, no running off down the road)
    const double held = std::clamp((age - 250.0) / 750.0, 0.0, 1.0);
    const double by = (std::clamp(age, -50.0, 250.0) + 750.0 * (held - 0.5 * held * held)) / 1000.0;
    const double turn_by = std::clamp(age, -50.0, 250.0) / 1000.0;
    double place[3], v[3], target[3];
    for (std::uint32_t a = 0; a < 3; ++a) {
        place[a] = rdf(state + 0x20u + 4u * a), v[a] = rdf(state + 0x30u + 4u * a);
        target[a] = place[a] + v[a] * by;
    }
    Measure &m = g_measure[kind_group(kind)];
    ++m.n, m.age += age, m.age_worst = std::max(m.age_worst, age), m.capped += age > 250.0 ? 1 : 0;
    const std::uint64_t picture = ps2::frame_count();
    double far = 0.0;
    for (int a = 0; a < 3; ++a) far += (target[a] - t->shown[a]) * (target[a] - t->shown[a]);
    const double since = now - t->prev_t;
    double shown[3];
    if (!t->any || since <= 0.0 || since > 250.0 || far > 9.0) {  // (new here, not shown for a quarter second, or put elsewhere: there at once)
        for (int a = 0; a < 3; ++a) shown[a] = t->p0[a] = target[a], t->v0[a] = t->vshown[a] = v[a];
        t->t0 = now, t->stamp = stamp, t->any = true, t->run = 0, ++m.fresh;
    } else {
        if (stamp != t->stamp) {
            for (int a = 0; a < 3; ++a) t->p0[a] = t->shown[a], t->v0[a] = t->vshown[a];
            t->t0 = t->prev_t, t->stamp = stamp;
        }
        const double tt = (now - t->t0) / 1000.0, x = blend > 0.0 ? std::min(1.0, tt * 1000.0 / blend) : 1.0;
        for (int a = 0; a < 3; ++a) {
            const double way = t->p0[a] + (t->v0[a] + (v[a] - t->v0[a]) * x) * tt;
            shown[a] = way + (target[a] - way) * x;
        }
        for (int a = 0; a < 3; ++a) t->vshown[a] = (shown[a] - t->shown[a]) / (since / 1000.0);
        // (the measure: how much the shown step changes from one picture to the next, cm)
        if (picture == t->picture + 1u && ++t->run >= 2) {
            double change = 0.0;
            for (int a = 0; a < 3; ++a) {
                const double d = shown[a] - 2.0 * t->shown[a] + t->last[a];
                change += d * d;
            }
            change = std::sqrt(change) * 100.0;
            ++m.moves, m.uneven += change, m.worst = std::max(m.worst, change), m.rough += change > 5.0 ? 1 : 0;
        } else if (picture != t->picture + 1u) {
            t->run = 0;
        }
    }
    for (int a = 0; a < 3; ++a) t->last[a] = t->shown[a], t->shown[a] = shown[a];
    t->prev_t = now, t->picture = picture;
    for (std::uint32_t a = 0; a < 3; ++a) {
        const float move = static_cast<float>(shown[a] - place[a]);
        wrf(state + 0x10u + 4u * a, rdf(state + 0x10u + 4u * a) + move);
        wrf(state + 0x20u + 4u * a, rdf(state + 0x20u + 4u * a) + move);
    }
    // the heading: the body's three axes (+0x50, +0x60, +0x70) turned about the world's up by the turn rate (AngularVelocity +0x98) for the age
    if (const double turn = static_cast<double>(rdf(state + 0x98u)) * turn_by; std::fabs(turn) > 1e-6 && std::fabs(turn) < 1.0) {
        const float co = static_cast<float>(std::cos(turn)), si = static_cast<float>(std::sin(turn));
        for (std::uint32_t row = 0x50u; row <= 0x70u; row += 0x10u) {
            const float x = rdf(state + row), y = rdf(state + row + 4u);
            wrf(state + row, x * co - y * si), wrf(state + row + 4u, x * si + y * co);
        }
    }
}
void race_report() {
    static const char *const kName[4] = {"players", "AI", "traffic", "police"};
    const Race &r = g_race;
    std::fprintf(stderr, "[clock] the race time %.1f s: this game %.2f ms off the race clock on average, %.1f at worst; %llu of %llu steps longer than a field, set anew %llu times\n", r.local / 1000.0,
                 r.steps ? r.off_sum / static_cast<double>(r.steps) : 0.0, r.off_worst, static_cast<unsigned long long>(r.long_steps), static_cast<unsigned long long>(r.steps), static_cast<unsigned long long>(r.again));
    g_race.off_sum = g_race.off_worst = 0, g_race.steps = g_race.long_steps = 0;
    for (int k = 0; k < 4; ++k) {
        Measure &o = g_measure[k];
        if (!o.n) continue;
        const double mv = static_cast<double>(std::max<std::uint64_t>(o.moves, 1));
        std::fprintf(stderr, "[clock]   %s: their states %.1f ms old on average (%.0f at worst, %.2f %% over 250 ms); the step changed by %.2f cm a picture on average, %.0f at worst, %.2f %% over 5 cm; put at once %llu times\n",
                     kName[k], o.age / static_cast<double>(o.n), o.age_worst, 100.0 * static_cast<double>(o.capped) / static_cast<double>(o.n), o.uneven / mv, o.worst, 100.0 * static_cast<double>(o.rough) / mv,
                     static_cast<unsigned long long>(o.fresh));
        o = Measure{};
    }
}
// a car's state for this picture, into the game's car: `in` (got bytes) is the newest heard of its kind
template <typename Packet> void show_state(int device, int kind, Packet &in, int got, double by_clock, std::uint32_t state) {
    // (before the race clock is set - the grid - the newest state as it is)
    (void)device, (void)by_clock;
    unpack_state(state, in.state, got - 8);
    if (race_clocked()) show_now(state, in.step, kind);
}
// The recorder for the redesign's bench (scripts/lan_bench.py, lan_redesign/BENCH.md; 2026-12-22): NFS_LAN_DUMP=<file> writes, each step, every car
// this device owns (its players, the host's AI opponents, its live traffic and police) as it stands on this device - the truth a display method
// is measured against. A record (152 bytes): step, index, kind, 0, the clock (microseconds), then 34 floats of the Car's State: Position +0x20,
// GeometryPosition +0x10, Velocity +0x30, Acceleration +0x40 (3 each), BodyMatrix +0x50 (16), AngularVelocity +0x90, AngularAcceleration +0xA0 (3 each).
// Nothing of the race is changed by it.
// And what this device SHOWS of the others' cars (the agreement test, scripts/lan_agree.py, lan_redesign/AGREE.md): the same record right after a
// puppet's state is written for the picture, kind | 0x80, the owner's device + 1 in the spare word, the index the owner's own record has, the
// step the newest state heard of it; the clock is the same steady one, so two games on one PC compare a shown place with the owner's at that moment.
void dump_state(std::uint32_t step, int index, int kind, std::uint32_t state, int owner = -1) {
    static std::FILE *const file = [] { const char *e = std::getenv("NFS_LAN_DUMP"); return e && *e ? std::fopen(e, "wb") : nullptr; }();
    if (!file) return;
    struct Record { std::uint32_t step; std::uint8_t index, kind; std::uint16_t zero; std::uint64_t clock; float f[34]; } r{};
    r.step = step, r.index = static_cast<std::uint8_t>(index), r.kind = static_cast<std::uint8_t>(owner < 0 ? kind : kind | 0x80), r.zero = static_cast<std::uint16_t>(owner + 1);
    r.clock = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    // (NFS_LAN_DUMP_TIME=race: the device's RACE time of the record in place of the clock - "what does each screen show for the same race time",
    // without the moment a loop happened to start on a loaded PC; how well a game's race time keeps to the clock is the [clock] line's figure)
    static const bool by_race = [] { const char *e = std::getenv("NFS_LAN_DUMP_TIME"); return e && *e == 'r'; }();
    if (by_race && race_clocked()) r.clock = static_cast<std::uint64_t>((g_race.go_at + race_now()) * 1000.0);
    int n = 0;
    for (const std::uint32_t at : {0x20u, 0x10u, 0x30u, 0x40u})
        for (std::uint32_t a = 0; a < 3; ++a) r.f[n++] = rdf(state + at + 4u * a);
    for (std::uint32_t a = 0; a < 16; ++a) r.f[n++] = rdf(state + 0x50u + 4u * a);
    for (const std::uint32_t at : {0x90u, 0xA0u})
        for (std::uint32_t a = 0; a < 3; ++a) r.f[n++] = rdf(state + at + 4u * a);
    std::fwrite(&r, sizeof r, 1, file);
    if (step % 600 == 0) std::fflush(file);
}
// a traffic car, each picture. One of the game's own six (drivers 50 ..): sent to the others, and another device's hit on it taken (its state after
// the hit, the car then a MELLOW physics car from that state - what the game's own contact makes of a hit traffic car). One of another device's
// (drivers 56 ..): a puppet as the players' cars are; parked while its owner has nothing live for it; this device's hit on it told to its owner.
void traffic_car(ps2::Cpu &c, std::uint32_t car, int number) {
    const std::uint32_t state = car + kCarState, body = ps2::ld32(car + 0x34u);
    if (number < 0 || (number >= kTrafficFirst && number < kTrafficFirst + kTraffic)) {  // (under 0: this device's police car -1 - its place)
        const int i = number < 0 ? kTraffic + (-1 - number) : number - kTrafficFirst;
        for (int k = 0; k < g.devices; ++k) {  // (the devices)
            static HitPacket hit;
            const int got = k == g.mydev ? 0 : ps2::net_get(k, kKindHit, &hit, static_cast<int>(sizeof hit));
            if (got != 8 + kPacked && got != 8 + kUnpacked) continue;
            if (hit.owner != g.mydev || hit.index != i || hit.count == g.hit_seen[k]) continue;
            g.hit_seen[k] = hit.count, ++g.traffic_hits;
            unpack_state(state, hit.state, got - 8);
            game_call2(c, game::Car_SetMovementMode, car, 4u);
        }
        static TrafficPacket out;
        out.step = race_clocked() ? race_stamp() : g.step, out.index = static_cast<std::uint8_t>(i), out.skin = ps2::ld8(ps2::ld32(car + 0x10u) + 5u);
        out.live = ps2::ld8(car + kCarRendering) && !ps2::ld32(car + kCarPoofed) ? 1 : 0;
        // (a police car's roof lights and siren: two words of the Car outside its State - CopLights 0 .. 2, TheSirenMode 0 .. 4)
        out.pad = i >= kTraffic ? static_cast<std::uint8_t>((ps2::ld32(car + kCarCopLights) & 0xFu) | ((ps2::ld32(car + kCarSiren) & 0xFu) << 4)) : 0;
        // (a car not out in the world: its 8-byte head only - most of the ten are parked most of the time)
        if (out.live) dump_state(g.step, i, i < kTraffic ? kKindTraffic + i : kKindCop + (i - kTraffic), state);  // (NFS_LAN_DUMP: the bench's recording)
        ps2::net_send(i < kTraffic ? kKindTraffic + i : kKindCop + (i - kTraffic), &out, 8 + (out.live ? pack_car(state, out.state) : 0));
        return;
    }
    const int slot = (number - kTrafficPuppets) / kStride, i = (number - kTrafficPuppets) % kStride;
    if (number < kTrafficPuppets || slot >= kSlots) return;
    const int owner = g.owner[slot];
    const int at = slot * kStride + i, kind = i < kTraffic ? kKindTraffic + i : kKindCop + (i - kTraffic);
    const std::uint32_t mode = ps2::ld32(car + kCarMovement);
    // (only this device's player's hit: a puppet also gets contacts of its own here - a wall its moved-on place touches, this device's traffic -
    // which are its owner's to work out, not ours: the player's car must be within 8 m)
    bool mine = false;
    for (int me = g.me; me < g.count && local(me); ++me)
        if (const std::uint32_t rc = racing_car_of(me)) {
            const std::uint32_t own = ps2::ld32(rc);
            const float dx = rdf(own + 0x60u) - rdf(car + 0x60u), dy = rdf(own + 0x64u) - rdf(car + 0x64u), dz = rdf(own + 0x68u) - rdf(car + 0x68u);
            mine = mine || dx * dx + dy * dy + dz * dz < 64.0f;
        }
    if (mine && owner >= 0 && (mode == 4u || mode == 1u) && g.tplain[at] && !g.tparked[at]) {  // hit here (the game's contact made it a physics car): its owner told
        static HitPacket hit;
        hit.count = ++g.hit_count, hit.owner = static_cast<std::uint8_t>(owner), hit.index = static_cast<std::uint8_t>(i);
        ps2::net_send(kKindHit, &hit, 8 + pack_state(state, hit.state));
        ++g.traffic_hit_here;
    }
    if (mode != 0u) game_call2(c, game::Car_SetMovementMode, car, 0u), g.tplain[at] = true;
    if (ps2::ld32(car + 0x20u) != 0u) game_call2(c, game::Car_SetControlMode, car, 0u);
    static TrafficPacket in;
    double age = 0.0;
    const int got = owner < 0 ? 0 : ps2::net_get(owner, kind, &in, static_cast<int>(sizeof in), &age);
    if (got == 8) in.live = 0;
    const bool live = (got == 8 + kPacked || got == 8 + kUnpacked || got == 8 + native::lan_state::kSmall) && in.index == i && in.live && !gone(owner);
    if (static const bool log = std::getenv("NFS_LAN_LOG") != nullptr; log && g.step % 300 == 1)
        std::fprintf(stderr, "[stream] step %u the puppet of device %d's traffic car %d: %d bytes heard (of %d), its live %u\n", g.step, owner + 1, i, got, static_cast<int>(sizeof in), in.live);
    g.tparked[at] = !live;
    ps2::st32(car + kCarPoofed, live ? 0u : 1u), ps2::st8(car + kCarRendering, live ? 1 : 0);
    if (body) ps2::st8(body + 0x11u, live ? 0 : 1), ps2::st8(body + 0x13u, live ? 1 : 0);
    if (i >= kTraffic) ps2::st32(car + kCarCopLights, live ? in.pad & 0xFu : 0u), ps2::st32(car + kCarSiren, live ? in.pad >> 4 : 0u);  // (parked: dark and silent)
    if (!live) return;
    show_state(owner, kind, in, got, age, state);
    dump_state(in.step, in.index, kind, state, owner);  // (NFS_LAN_DUMP: what this device shows of it)
    if (const std::uint32_t ride = ps2::ld32(car + 0x10u); ride && ps2::ld8(ride + 5u) != in.skin) game_call2(c, game::Car_SwitchSkin, car, in.skin);
    if (i < kTraffic) ++g.traffic_shown;
    else ++g.cops_shown;
}

void start_frame(ps2::Cpu &c) {
    const std::uint32_t rc = ps2::ld32(game::pRaceCoordinator), state = rc ? ps2::ld32(rc) : 0u;
    if (state != 1u) {
        if (state == 0u) g.ready = g.go = false, g.released = false, g.host_over = false, g.held = 0, g_race = Race{};
        return;
    }
    // (the automatic test, NFS_LAN_AUTO: ready by itself after 600 pictures of the start screen - a windowless game's timed button press is
    // sometimes not taken by the screen, and the race then never starts)
    static unsigned shown = 0;
    static const bool automatic = std::getenv("NFS_LAN_AUTO") != nullptr;
    static const unsigned after = [] { const char *v = std::getenv("NFS_LAN_AUTO_READY"); return v ? static_cast<unsigned>(std::atoi(v)) : 600u; }();  // (tests: pictures)
    if (g.ready) shown = 0;
    else if (automatic && ++shown > after) g.ready = true, std::fprintf(stderr, "[stream] this player is ready (the automatic test)\n");
    // the host's AI opponents' names (its game's own DriverInfo::GetName for each): told to the others, whose lists then show the same ones
    if (g.count > g.humans) {
        static char names[10][32];
        if (g.mydev == 0) {
            for (int k = g.humans; k < g.count && k - g.humans < 10; ++k) {
                const std::uint32_t racing = racing_car_of(k), car = racing ? ps2::ld32(racing) : 0u, driver = car ? ps2::ld32(car + kCarDriver) : 0u;
                if (!driver) continue;
                const ps2::Cpu saved = c;
                {
                    ps2::NoUnwind hold;
                    c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
                    c.r[4].sd[0] = static_cast<std::int32_t>(driver);
                    ps2::call(c, game::DriverInfo_GetName, 32);
                }
                const std::uint32_t name = c.r[2].w[0];
                c = saved;
                for (std::uint32_t b = 0; b < 32u; ++b) names[k - g.humans][b] = name && b < 31u && (b == 0 || names[k - g.humans][b - 1]) ? static_cast<char>(ps2::ld8(name + b)) : 0;
            }
            ps2::net_send(kKindNames, names, static_cast<int>(sizeof names));
        } else if (ps2::net_get(0, kKindNames, names, static_cast<int>(sizeof names)) == static_cast<int>(sizeof names)) {
            for (int k = g.humans; k < g.count && k - g.humans < 10; ++k)
                for (std::uint32_t b = 0; b < 32u; ++b) ps2::st8(native::modern_memory::kStreamNames + static_cast<std::uint32_t>(k) * 32u + b, b < 31u ? static_cast<std::uint8_t>(names[k - g.humans][b]) : 0);
        }
    }
    // (the race clock: the host names the moment of the start, 300 ms on from when it sees everybody ready; every device starts at that moment
    // of the one clock, so the countdown and the race time are the same everywhere)
    static ReadyPacket mine;
    mine.ready = g.ready ? 1 : 0, mine.round = g_round, mine.go_at = g.mydev == 0 ? g_race.go_at : 0.0;
    ps2::net_send(kKindReady, &mine, static_cast<int>(sizeof mine));
    if (!g.ready || g.go) return;
    ReadyPacket theirs;
    if (g.mydev == 0 || !clock_on()) {
        if (!g_race.go_at || !clock_on()) {
            for (int k = 0; k < g.devices; ++k) {
                if (k == g.mydev) continue;
                const double quiet = ps2::net_quiet_ms(k);
                if (quiet > 5000.0) continue;  // (a device gone: not waited for)
                if (ps2::net_get(k, kKindReady, &theirs, static_cast<int>(sizeof theirs)) != static_cast<int>(sizeof theirs) || !theirs.ready || theirs.round != g_round) return;
            }
            if (clock_on()) {
                g_race.go_at = ps2::net_clock_ms() + 300.0;
                mine.go_at = g_race.go_at;
                ps2::net_send(kKindReady, &mine, static_cast<int>(sizeof mine));
            }
        }
    } else {
        bool sure = false;
        ps2::net_clock_ms(&sure);
        if (!sure || ps2::net_get(0, kKindReady, &theirs, static_cast<int>(sizeof theirs)) != static_cast<int>(sizeof theirs) || theirs.go_at == 0.0 || theirs.round != g_round) return;
        g_race.go_at = theirs.go_at;
    }
    if (clock_on() && ps2::net_clock_ms() < g_race.go_at) return;
    g.go = true;
    if (clock_on()) std::fprintf(stderr, "[clock] the race starts %.1f ms after its moment on the race clock\n", ps2::net_clock_ms() - g_race.go_at);
    const ps2::Cpu saved = c;
    {
        ps2::NoUnwind hold;
        g.posting = true;
        c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
        c.r[4].sd[0] = static_cast<std::int32_t>(rc), c.r[5].sd[0] = 4, c.r[6].sd[0] = 0;
        ps2::call(c, game::RaceCoordinator_PostMessage, 32);
        g.posting = false;
    }
    c = saved;
    std::fprintf(stderr, "[stream] every player is ready: the race starts (frame %llu)\n", static_cast<unsigned long long>(ps2::frame_count()));
}
}  // namespace

// TrafficTeleporter::DoTimestep(float) (beta 0021D0D8 / release 002227E0: one traffic car out of sight moved ahead of the player a period, from the
// traffic range of the world's car table): run with the range cut to the game's own six, so the other devices' traffic cars behind them are never
// taken (and the turn's count is the one-player game's)
bool teleporter(ps2::Cpu &c) {
    if (g.teleporting) return false;
    const std::uint32_t ghosts = native::ghost::cars();  // (ghost.cpp: its cars stand behind the game's six too)
    if (!on() && !ghosts) return false;
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (!world) return false;
    const std::uint32_t total = ps2::ld32(world + 0x1Cu), first = ps2::ld32(world + 0x28u);
    const std::uint32_t own = on() ? static_cast<std::uint32_t>(g.ntraffic) : total - first - std::min(total - first, ghosts);
    if (total <= first + own) return false;
    if (!own) return true;  // (no traffic of this device's own: nothing to recycle - the cars there are the others' police)
    ps2::st32(world + 0x1Cu, first + own);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g.teleporting = true;
        ps2::call(c, game::TrafficTeleporter_DoTimestep, 32);
        g.teleporting = false;
    }
    c.r[31] = ra;
    ps2::st32(world + 0x1Cu, total);
    return true;
}

namespace {
Event &queue_event(std::uint8_t type, std::uint32_t a, float f0 = 0, float f1 = 0, float f2 = 0, float f3 = 0, float f4 = 0) {
    Event &e = g.events[g.ev_seq % kEvents];
    e = Event{};
    e.seq = ++g.ev_seq, e.type = type, e.a = a, e.f[0] = f0, e.f[1] = f1, e.f[2] = f2, e.f[3] = f3, e.f[4] = f4;
    return e;
}
bool is_puppet(std::uint32_t car) {
    const std::uint32_t driver = car ? ps2::ld32(car + kCarDriver) : 0u;
    if (!driver) return false;
    if (ps2::ld32(driver + 8u) == kDriverTraffic) return static_cast<std::int8_t>(ps2::ld8(driver + 1u)) >= kTrafficPuppets;
    return puppet(car);
}
}  // namespace

// tCopManager::MonitorSpikeBelts (beta 00221F98 / release 00227758; every frame): it tests every car of the world against every spike strip, and a
// first blown tyre on an AI-racer-typed car writes its AI controller and starts a pullover - another player's car here has the 12-byte
// NullController: the heap would be corrupted. Around the game's check every puppet's BlownTireBits (Car +0x84C) is "all four": its test skips them.
bool monitor_spike_belts(ps2::Cpu &c) {
    if (!on() || g.monitoring) return false;
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (!world) return false;
    const std::uint32_t table = world + (native::modern_memory::limits_on() ? 0x1730u : 0x2Cu), cars = std::min<std::uint32_t>(ps2::ld32(world + 0x1Cu), 64u);
    std::uint8_t kept[64];
    for (std::uint32_t i = 0; i < cars; ++i)
        if (const std::uint32_t car = ps2::ld32(table + i * 4u); is_puppet(car)) kept[i] = ps2::ld8(car + kCarBlownTires), ps2::st8(car + kCarBlownTires, 0x0F);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g.monitoring = true;
        ps2::call(c, game::tCopManager_MonitorSpikeBelts, 32);
        g.monitoring = false;
    }
    c.r[31] = ra;
    for (std::uint32_t i = 0; i < cars; ++i)
        if (const std::uint32_t car = ps2::ld32(table + i * 4u); is_puppet(car)) ps2::st8(car + kCarBlownTires, kept[i]);
    return true;
}
// TrafficTeleporter::TryToTeleportCar(teleporter, Car *) (beta 0021D380 / release 00222A90): the game moves a traffic car this device's player
// cannot see to a new place ahead. Another player may be right behind or beside that car (the lead, 2026-12-21: traffic vanished in front of the
// player who was catching up): a car within 250 of any other player's car stays where it is this time.
bool try_teleport(ps2::Cpu &c) {
    if (!on()) return false;
    const std::uint32_t car = c.r[5].w[0];
    static std::uint64_t kept = 0;
    for (int k = 0; car && k < g.count; ++k) {
        const std::uint32_t other = local(k) || !human(k) ? 0u : car_of(k);
        if (!other || away(k)) continue;
        const float dx = rdf(car + 0x60u) - rdf(other + 0x60u), dy = rdf(car + 0x64u) - rdf(other + 0x64u);
        if (dx * dx + dy * dy < 250.0f * 250.0f) {
            if ((++kept & (kept - 1)) == 0) std::fprintf(stderr, "[stream] traffic: a car near player %d is not moved away (%llu times)\n", k + 1, static_cast<unsigned long long>(kept));
            return true;
        }
    }
    return false;
}
// tCopManager::RequestRoadBlock(mgr, tPursuit *, f12) (beta 00220B08 / release 00226298; answers 0 when it finds no place or no cops). Every device's
// police make roadblocks of their own, and all are shown everywhere: two players together met two (the lead, 2026-12-21: "only the host's police set up
// roadblocks when close, if roadblocks are VERY close choose one"). So this device's police make none while the host's player (device 1) is within 600
// (the game looks 600 ahead for a roadblock's place), nor while a roadblock of a device with a lower number stands within 800 of this player.
bool request_roadblock(ps2::Cpu &c) {
    if (!on()) return false;
    const std::uint32_t mine = car_of(g.me);
    if (!mine) return false;
    const float x = rdf(mine + 0x60u), y = rdf(mine + 0x64u);
    const char *why = nullptr;
    for (int k = 0; !why && g.mydev != 0 && !gone(0) && k < g.humans && g.dev[k] == 0; ++k)
        if (const std::uint32_t host = car_of(k)) {
            const float dx = rdf(host + 0x60u) - x, dy = rdf(host + 0x64u) - y;
            if (dx * dx + dy * dy < 600.0f * 600.0f) why = "the host's player is close: its police make them";
        }
    for (int i = 0; !why && i < kBarrelSets; ++i)
        if (g.barrels[i].used && g.barrels[i].device < g.mydev) {
            const float dx = g.barrels[i].x - x, dy = g.barrels[i].y - y;
            if (dx * dx + dy * dy < 800.0f * 800.0f) why = "another device's roadblock stands close by";
        }
    if (!why) {
        float d = -1.0f;
        if (const std::uint32_t other = car_of(g.mydev == 0 ? g.nlocal : 0)) d = std::sqrt((rdf(other + 0x60u) - x) * (rdf(other + 0x60u) - x) + (rdf(other + 0x64u) - y) * (rdf(other + 0x64u) - y));
        static std::uint64_t asked = 0;
        if ((++asked & (asked - 1)) == 0) std::fprintf(stderr, "[stream] police: this device's ask for a roadblock (player %d is %.0f away; %llu times)\n", g.mydev == 0 ? g.nlocal + 1 : 1, static_cast<double>(d), static_cast<unsigned long long>(asked));
        return false;
    }
    static std::uint64_t skipped = 0;
    if ((++skipped & (skipped - 1)) == 0) std::fprintf(stderr, "[stream] police: no roadblock of this device's (%s; %llu times)\n", why, static_cast<unsigned long long>(skipped));
    c.r[2].sd[0] = 0;
    return true;
}
// this device's police lay a spike strip / take a roadblock's strips away, put a roadblock's barrel down / let the barrels go: told to the others
// (tCopManager::AddSpikeStrip(mgr, bVector2 *start, bVector2 *end, id, f12 lifetime) 00221F10 / 002276D0; DeleteRoadBlockSpikeStrips(mgr, id)
// 00222420 / 00227BE8; tBarricadeManager::CreateBarricade(mgr, bVector3 *) 00248538 / 0024F0A8 - a barrel a call; BlinkBlinkPoof(mgr, f12 time)
// 00248670 / 0024F1E0; its destructor 00248468 / 0024EFD8). The game's own code runs on (false).
namespace {
void game_call_f(ps2::Cpu &c, std::uint32_t fn, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2, std::uint32_t a3, float f12);
}  // namespace
bool add_spike_strip(ps2::Cpu &c) {
    if (!on() || g.applying) return false;
    float life;
    std::memcpy(&life, &c.f[12], 4);
    Event &e = queue_event(kEvStrip, c.r[7].w[0], rdf(c.r[5].w[0]), rdf(c.r[5].w[0] + 4u), rdf(c.r[6].w[0]), rdf(c.r[6].w[0] + 4u), life);
    // The strip's place in the world goes along (the lead, 2026-12-22: "the spikes dont show up for the joined users"): tSpikeStrip::Init takes the
    // road's height at both ends from the track's topology (GetVectorOnTrack -> TopologyCoordinate::GetElevation), which a device far from the
    // roadblock does not answer rightly - its strip blew tyres (the test is flat) but lay out of sight. So the game's function is run here, now,
    // and its strip's first and last piece (tSpikeStrip nNumElements +0x28, Elements +0x30, 0x70 each: Enabled +0xC, Matrix +0x20, its place
    // +0x50) are sent: f[5] the count, f[6..8] / f[9..11] the two places.
    const std::uint32_t mgr = c.r[4].w[0];
    game_call_f(c, game::tCopManager_AddSpikeStrip, mgr, c.r[5].w[0], c.r[6].w[0], c.r[7].w[0], life);
    int pieces = 0;
    if (const std::uint32_t strip = ps2::ld32(mgr + 80u); strip && strip != mgr + 80u) {
        pieces = std::clamp(static_cast<int>(ps2::ld32(strip + 0x28u)), 0, 20);
        const std::uint32_t first = strip + 0x30u + 0x50u, last = first + 0x70u * static_cast<std::uint32_t>(std::max(pieces - 1, 0));
        e.f[5] = static_cast<float>(pieces);
        for (std::uint32_t a = 0; a < 3; ++a) e.f[6 + a] = rdf(first + 4u * a), e.f[9 + a] = rdf(last + 4u * a);
    }
    std::fprintf(stderr, "[stream] this device's police lay a spike strip (roadblock %d, %.0f s; %d pieces from %.1f %.1f %.1f)\n", static_cast<std::int32_t>(c.r[7].w[0]), static_cast<double>(life),
                 pieces, static_cast<double>(e.f[6]), static_cast<double>(e.f[7]), static_cast<double>(e.f[8]));
    if (const std::uint32_t strip = ps2::ld32(mgr + 80u), model = strip ? ps2::ld32(strip + 0x30u + 8u) : 0u; model)
        std::fprintf(stderr, "[stream]   its first piece: model %08X (name %08X, solid %08X), shown %u\n", model, ps2::ld32(model + 8u), ps2::ld32(model + 0x10u), ps2::ld32(strip + 0x30u + 0xCu));
    return true;  // (done above)
}
bool delete_spike_strips(ps2::Cpu &c) {
    if (on() && !g.applying) queue_event(kEvStripGone, c.r[5].w[0]);
    return false;
}
bool create_barricade(ps2::Cpu &c) {
    if (on() && !g.applying) queue_event(kEvBarrel, c.r[4].w[0], rdf(c.r[5].w[0]), rdf(c.r[5].w[0] + 4u), rdf(c.r[5].w[0] + 8u));
    return false;
}
bool barricade_poof(ps2::Cpu &c) {
    if (!on() || g.applying) return false;
    float t;
    std::memcpy(&t, &c.f[12], 4);
    queue_event(kEvBarrelsPoof, c.r[4].w[0], t);
    return false;
}
bool barricade_gone(ps2::Cpu &c) {
    if (on() && !g.applying && (c.r[4].w[0] < kBarrelManagers || c.r[4].w[0] >= kBarrelManagers + kBarrelSets * 0x40u)) queue_event(kEvBarrelsGone, c.r[4].w[0]);
    return false;
}

// The helicopter's weapons. Rocket::LaunchRocket(rocket, bMatrix4 *, bVector3 *velocity, Car *target) (beta 001BC640 / release 001BF528) and
// DroppedBomb::LaunchBomb(bomb, bMatrix4 *, bVector3 *velocity) (beta 001BCFA8 / release 001BFE90: a smoke bomb or dropped spikes - which, by the
// Chopper's BombRunType +0x324: 1 / 2 smoke, 3 spikes) are called with everything random already drawn: the launch goes to the others as it is,
// who make the same munition (events_frame); each device's own physics then acts on its own cars (a blast skips cars without a mover: the puppets).
bool launch_rocket(ps2::Cpu &c) {
    if (!on() || g.applying) return false;
    const int target = player_of(c.r[7].w[0]);
    Event &e = queue_event(kEvRocket, static_cast<std::uint32_t>(target < 0 ? g.me : target));
    for (std::uint32_t i = 0; i < 16u; ++i) e.f[i] = rdf(c.r[5].w[0] + 4u * i);
    for (std::uint32_t i = 0; i < 3u; ++i) e.f[16 + i] = rdf(c.r[6].w[0] + 4u * i);
    std::fprintf(stderr, "[stream] this device's helicopter fires a rocket\n");
    return false;
}
bool launch_bomb(ps2::Cpu &c) {
    if (!on() || g.applying) return false;
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld), chopper = world ? ps2::ld32(world + 0x18u) : 0u;
    const bool spikes = chopper && ps2::ld32(chopper + 0x324u) == 3u;
    Event &e = queue_event(spikes ? kEvSpikeBomb : kEvSmokeBomb, 0);
    for (std::uint32_t i = 0; i < 16u; ++i) e.f[i] = rdf(c.r[5].w[0] + 4u * i);
    for (std::uint32_t i = 0; i < 3u; ++i) e.f[16 + i] = rdf(c.r[6].w[0] + 4u * i);
    std::fprintf(stderr, "[stream] this device's helicopter drops %s\n", spikes ? "spikes" : "a smoke bomb");
    return false;
}

namespace {
void game_call_f(ps2::Cpu &c, std::uint32_t fn, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2, std::uint32_t a3, float f12) {
    const ps2::Cpu saved = c;
    {
        ps2::NoUnwind hold;
        g.applying = true;
        c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
        c.r[4].sd[0] = static_cast<std::int32_t>(a0), c.r[5].sd[0] = static_cast<std::int32_t>(a1), c.r[6].sd[0] = static_cast<std::int32_t>(a2), c.r[7].sd[0] = static_cast<std::int32_t>(a3);
        std::memcpy(&c.f[12], &f12, 4);
        ps2::call(c, fn, 32);
        g.applying = false;
    }
    c = saved;
}
std::uint32_t barrel_set(ps2::Cpu &c, int device, std::uint32_t key, bool make) {
    for (int i = 0; i < kBarrelSets; ++i)
        if (g.barrels[i].used && g.barrels[i].device == device && g.barrels[i].key == key) return kBarrelManagers + static_cast<std::uint32_t>(i) * 0x40u;
    for (int i = 0; make && i < kBarrelSets; ++i)
        if (!g.barrels[i].used) {
            g.barrels[i] = {true, device, key, 0.0f, 0.0f};
            const std::uint32_t m = kBarrelManagers + static_cast<std::uint32_t>(i) * 0x40u;
            game_call_f(c, game::tBarricadeManager_ctor, m, 0, 0, 0, 0.0f);
            return m;
        }
    return 0;
}
// the events: this device's out, the others' acted on with the game's own functions (the strips under ids of their own, 0x10000 + device x 0x100 +
// the id's low byte, so this device's own roadblocks never take them away)
void events_frame(ps2::Cpu &c) {
    if (g.ev_seq) {
        static EventPacket out;
        for (int i = 0; i < kEvents; ++i) out.e[i] = g.events[i];
        ps2::net_send(kKindEvents, &out, static_cast<int>(sizeof out));
    }
    const std::uint32_t cops = ps2::ld32(game::pCopManager), scratch = native::modern_memory::kStreamScratch + 0x10u;
    for (int k = 0; k < g.devices; ++k) {  // (the devices)
        static EventPacket in;
        if (k == g.mydev || ps2::net_get(k, kKindEvents, &in, static_cast<int>(sizeof in)) != static_cast<int>(sizeof in)) continue;
        for (;;) {  // (in their order: the lowest number not seen yet)
            const Event *next = nullptr;
            for (const Event &e : in.e)
                if (e.seq > g.ev_seen[k] && (!next || e.seq < next->seq)) next = &e;
            if (!next) break;
            const Event &e = *next;
            g.ev_seen[k] = e.seq, ++g.ev_applied;
            const std::uint32_t id = 0x10000u + static_cast<std::uint32_t>(k) * 0x100u + (e.a & 0xFFu);
            if (e.type == kEvStrip && cops) {
                wrf(scratch, e.f[0]), wrf(scratch + 4u, e.f[1]), wrf(scratch + 8u, e.f[2]), wrf(scratch + 12u, e.f[3]);
                game_call_f(c, game::tCopManager_AddSpikeStrip, cops, scratch, scratch + 8u, id, e.f[4]);
                // its pieces put where the owner's lie (Init's own way: X along the strip, Y = up x X, Z = X x Y, a piece each step)
                float was = 0.0f;
                const int pieces = std::clamp(static_cast<int>(e.f[5]), 0, 20);
                if (const std::uint32_t strip = ps2::ld32(cops + 80u); pieces > 0 && strip && strip != cops + 80u) {
                    was = rdf(strip + 0x30u + 0x58u);
                    float x[3], y[3], z[3], step[3] = {}, len = 0.0f;
                    for (int a = 0; a < 3; ++a) x[a] = e.f[9 + a] - e.f[6 + a], len += x[a] * x[a];
                    len = std::sqrt(len);
                    if (pieces > 1 && len > 0.01f) {
                        for (int a = 0; a < 3; ++a) step[a] = x[a] / static_cast<float>(pieces - 1), x[a] /= len;
                    } else {  // (one piece: along the strip's two ends on the ground)
                        x[0] = e.f[2] - e.f[0], x[1] = e.f[3] - e.f[1], x[2] = 0.0f;
                        const float l = std::sqrt(x[0] * x[0] + x[1] * x[1]);
                        x[0] = l > 0.0f ? x[0] / l : 1.0f, x[1] = l > 0.0f ? x[1] / l : 0.0f;
                    }
                    y[0] = -x[1], y[1] = x[0], y[2] = 0.0f;  // (0 0 1) x X
                    const float yl = std::sqrt(y[0] * y[0] + y[1] * y[1]);
                    if (yl > 0.0f) y[0] /= yl, y[1] /= yl;
                    z[0] = x[1] * y[2] - x[2] * y[1], z[1] = x[2] * y[0] - x[0] * y[2], z[2] = x[0] * y[1] - x[1] * y[0];
                    ps2::st32(strip + 0x28u, static_cast<std::uint32_t>(pieces));
                    for (int i = 0; i < pieces; ++i) {
                        const std::uint32_t m = strip + 0x30u + 0x70u * static_cast<std::uint32_t>(i) + 0x20u;
                        for (std::uint32_t a = 0; a < 3; ++a) {
                            wrf(m + 4u * a, x[a]), wrf(m + 0x10u + 4u * a, y[a]), wrf(m + 0x20u + 4u * a, z[a]);
                            wrf(m + 0x30u + 4u * a, e.f[6 + a] + step[a] * static_cast<float>(i));
                        }
                        wrf(m + 0xCu, 0.0f), wrf(m + 0x1Cu, 0.0f), wrf(m + 0x2Cu, 0.0f), wrf(m + 0x3Cu, 1.0f);
                        ps2::st32(m - 0x20u + 0xCu, 1u);
                    }
                }
                std::fprintf(stderr, "[stream] device %d's police laid a spike strip: laid here too (%.0f %.0f to %.0f %.0f, %.0f s; %d pieces at the owner's height %.1f, this device's own answer was %.1f)\n", k + 1,
                             static_cast<double>(e.f[0]), static_cast<double>(e.f[1]), static_cast<double>(e.f[2]), static_cast<double>(e.f[3]), static_cast<double>(e.f[4]), pieces, static_cast<double>(e.f[8]),
                             static_cast<double>(was));
                if (const std::uint32_t strip = ps2::ld32(cops + 80u), model = strip ? ps2::ld32(strip + 0x30u + 8u) : 0u; model)
                    std::fprintf(stderr, "[stream]   its first piece: model %08X (name %08X, solid %08X), shown %u\n", model, ps2::ld32(model + 8u), ps2::ld32(model + 0x10u), ps2::ld32(strip + 0x30u + 0xCu));
            } else if (e.type == kEvStripGone && cops) {
                game_call_f(c, game::tCopManager_DeleteRoadBlockSpikeStrips, cops, id, 0, 0, 0.0f);
            } else if (e.type == kEvBarrel) {
                if (const std::uint32_t m = barrel_set(c, k, e.a, true)) {
                    wrf(scratch, e.f[0]), wrf(scratch + 4u, e.f[1]), wrf(scratch + 8u, e.f[2]), wrf(scratch + 12u, 0.0f);
                    g.barrels[(m - kBarrelManagers) / 0x40u].x = e.f[0], g.barrels[(m - kBarrelManagers) / 0x40u].y = e.f[1];
                    game_call_f(c, game::tBarricadeManager_CreateBarricade, m, scratch, 0, 0, 0.0f);
                    std::fprintf(stderr, "[stream] device %d's roadblock: a barrel at %.0f %.0f %.0f put here too\n", k + 1, static_cast<double>(e.f[0]), static_cast<double>(e.f[1]),
                                 static_cast<double>(e.f[2]));
                }
            } else if (e.type == kEvRocket || e.type == kEvSmokeBomb || e.type == kEvSpikeBomb) {
                // (the munitions' pools: Rocket 3, SmokeBomb 14, DroppedSpikes 8 slots - the game makes them with no check: a full pool here drops the launch)
                const std::uint32_t pool = ps2::ld32(e.type == kEvRocket ? game::Rocket_RocketSlotPool : e.type == kEvSmokeBomb ? game::SmokeBomb_SmokeBombSlotPool : game::DroppedSpikes_DroppedSpikesSlotPool);
                const std::uint32_t mat = scratch + 0x30u, vel = scratch + 0x70u, target = e.type == kEvRocket ? car_of(static_cast<int>(e.a)) : 0u;
                if (!pool || !ps2::ld32(pool + 0x10u) || (e.type == kEvRocket && !target)) continue;
                for (std::uint32_t i = 0; i < 16u; ++i) wrf(mat + 4u * i, e.f[i]);
                for (std::uint32_t i = 0; i < 3u; ++i) wrf(vel + 4u * i, e.f[16 + i]);
                wrf(vel + 12u, 0.0f);
                const ps2::Cpu saved = c;
                {
                    ps2::NoUnwind hold;
                    g.applying = true;
                    c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
                    c.r[4].sd[0] = static_cast<std::int32_t>(pool);
                    ps2::call(c, game::bOMalloc, 32);
                    const std::uint32_t made = c.r[2].w[0];
                    if (made) {
                        c.r[4].sd[0] = static_cast<std::int32_t>(made);
                        ps2::call(c, e.type == kEvRocket ? game::Rocket_ctor : e.type == kEvSmokeBomb ? game::SmokeBomb_ctor : game::DroppedSpikes_ctor, 32);
                        c.r[4].sd[0] = static_cast<std::int32_t>(made), c.r[5].sd[0] = static_cast<std::int32_t>(mat), c.r[6].sd[0] = static_cast<std::int32_t>(vel);
                        c.r[7].sd[0] = static_cast<std::int32_t>(target);
                        ps2::call(c, e.type == kEvRocket ? game::Rocket_LaunchRocket : game::DroppedBomb_LaunchBomb, 32);
                    }
                    g.applying = false;
                }
                c = saved;
                std::fprintf(stderr, "[stream] device %d's helicopter: %s launched here too\n", k + 1, e.type == kEvRocket ? "a rocket" : e.type == kEvSmokeBomb ? "a smoke bomb" : "spikes");
            } else if (e.type == kEvBarrelsPoof) {
                if (const std::uint32_t m = barrel_set(c, k, e.a, false)) game_call_f(c, game::tBarricadeManager_BlinkBlinkPoof, m, 0, 0, 0, e.f[0]);
            } else if (e.type == kEvBarrelsGone) {
                if (const std::uint32_t m = barrel_set(c, k, e.a, false)) {
                    game_call_f(c, game::tBarricadeManager_dtor, m, 0, 0, 0, 0.0f);
                    g.barrels[(m - kBarrelManagers) / 0x40u].used = false;
                }
            }
        }
    }
    // the helicopters: this device's out, the others' shown
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (world != g.heli_world) {
        g.heli_world = world;
        for (std::uint32_t &h : g.heli) h = 0;  // (the last world's objects went with it)
    }
    if (const std::uint32_t chopper = world ? ps2::ld32(world + 0x18u) : 0u) {
        // (tests, NFS_LAN_SPIKES=1: every bomb run of this device's helicopter drops spikes - BombRunType +0x324: 1 / 2 smoke, 3 spikes)
        static const bool spikes = std::getenv("NFS_LAN_SPIKES") != nullptr;
        if (const std::uint32_t run = ps2::ld32(chopper + 0x324u); spikes && (run == 1u || run == 2u)) ps2::st32(chopper + 0x324u, 3u);
        static HeliPacket out;
        const std::uint32_t object = ps2::ld32(chopper + 4u);
        out.visible = object && ps2::ld32(object + 0xCu) ? 1 : 0;
        for (std::uint32_t b = 0; object && b < 64u; ++b) out.matrix[b] = ps2::ld8(object + 0x20u + b);
        // (the race clock: its race time, 24 bits of 1/16 ms - the differences are taken in 24 bits)
        if (const std::uint32_t stamp = race_clocked() ? race_stamp() : 0u; true) out.pad[0] = static_cast<std::uint8_t>(stamp), out.pad[1] = static_cast<std::uint8_t>(stamp >> 8), out.pad[2] = static_cast<std::uint8_t>(stamp >> 16);
        ps2::net_send(kKindHeli, &out, static_cast<int>(sizeof out));
    }
    for (int k = 0; world && k < g.devices; ++k) {
        static HeliPacket in;
        if (k == g.mydev) continue;
        const bool heard = ps2::net_get(k, kKindHeli, &in, static_cast<int>(sizeof in)) == static_cast<int>(sizeof in) && !gone(k);
        // (as the cars: the next record each picture, one behind the newest - the lead, 2026-12-22: "can we include everything in this way?")
        // (off with the hit window, by the same word of the lead: the netcode as in the race he liked - the helicopter at its newest record;
        // NFS_LAN_HELI=1: moved on to now)
        static const bool heli_on = [] { const char *e = std::getenv("NFS_LAN_HELI"); return e && *e == '1'; }();
        if (heard && in.visible && race_clocked() && heli_on) {
            // as the cars (the race clock): its newest place moved on for its true age by its velocity - the way it went between its last two
            // records - a quarter second at most
            struct Seen { std::uint32_t stamp = 0, before_stamp = 0; float at[3] = {}, before[3] = {}; bool any = false, two = false; };
            static Seen seen[16];
            Seen &o = seen[k & 15];
            const std::uint32_t stamp = static_cast<std::uint32_t>(in.pad[0]) | static_cast<std::uint32_t>(in.pad[1]) << 8 | static_cast<std::uint32_t>(in.pad[2]) << 16;
            const auto apart = [](std::uint32_t a, std::uint32_t b) { return static_cast<double>(static_cast<std::int32_t>((a - b) << 8) >> 8) / 16.0; };  // (ms, in 24 bits)
            float place[3];
            std::memcpy(place, in.matrix + 48, sizeof place);
            if (!o.any || stamp != o.stamp) {
                o.two = o.any && std::fabs(apart(stamp, o.stamp)) < 500.0;
                for (int a = 0; a < 3; ++a) o.before[a] = o.at[a], o.at[a] = place[a];
                if (std::fabs(o.at[0] - o.before[0]) + std::fabs(o.at[1] - o.before[1]) + std::fabs(o.at[2] - o.before[2]) > 5.0f) o.two = false;  // (put elsewhere)
                o.before_stamp = o.stamp, o.stamp = stamp, o.any = true;
            }
            if (const double between = apart(o.stamp, o.before_stamp); o.two && between > 1.0) {
                const double age = std::clamp(apart(race_stamp() & 0xFFFFFFu, stamp), 0.0, 250.0);
                for (int a = 0; a < 3; ++a) place[a] += static_cast<float>(static_cast<double>(o.at[a] - o.before[a]) / between * age);
                std::memcpy(in.matrix + 48, place, sizeof place);
            }
        }
        const bool visible = heard && in.visible;
        if (visible && !g.heli[k]) {
            // a WorldObject of our own: bOMalloc(WorldObjectSlotPool), WorldObject::WorldObject(this, bStringHash("TRACK_HELICOPTER"), 0, true)
            const std::uint32_t pool = ps2::ld32(game::WorldObjectSlotPool), name = scratch + 0x90u;
            static const char kName[] = "TRACK_HELICOPTER";
            for (std::uint32_t b = 0; b < sizeof kName; ++b) ps2::st8(name + b, static_cast<std::uint8_t>(kName[b]));
            if (pool && ps2::ld32(pool + 0x10u)) {
                const ps2::Cpu saved = c;
                {
                    ps2::NoUnwind hold;
                    c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
                    c.r[4].sd[0] = static_cast<std::int32_t>(name);
                    ps2::call(c, game::bStringHash, 32);
                    const std::uint32_t hash = c.r[2].w[0];
                    c.r[4].sd[0] = static_cast<std::int32_t>(pool);
                    ps2::call(c, game::bOMalloc, 32);
                    if (const std::uint32_t made = c.r[2].w[0]) {
                        c.r[4].sd[0] = static_cast<std::int32_t>(made), c.r[5].sd[0] = static_cast<std::int32_t>(hash), c.r[6].sd[0] = 0, c.r[7].sd[0] = 1;
                        ps2::call(c, game::WorldObject_ctor, 32);
                        g.heli[k] = made;
                    }
                }
                c = saved;
                std::fprintf(stderr, "[stream] device %d's helicopter is out: shown here (object %08X)\n", k + 1, g.heli[k]);
            }
        }
        if (const std::uint32_t object = g.heli[k]) {
            ps2::st32(object + 0xCu, visible ? 1u : 0u);
            for (std::uint32_t b = 0; visible && b < 64u; ++b) ps2::st8(object + 0x20u + b, in.matrix[b]);
            if (visible) ++g.heli_shown;
        }
    }
    for (int i = 0; i < kBarrelSets; ++i)  // (their timers: tBarricadeManager::Update(mgr, f12 the step's time) 002486F8 / 0024F268)
        if (g.barrels[i].used) game_call_f(c, game::tBarricadeManager_Update, kBarrelManagers + static_cast<std::uint32_t>(i) * 0x40u, 0, 0, 0, rdf(game::WorldTimeElapsed));
}
}  // namespace

// each picture (render_hooks.cpp): this device's car out, the others' cars in
// PrepareRealTimestep's hook asks (native/port/fixed_tick.cpp; `fields`: the machine's fields since the last loop): this loop's step in seconds
// so that the game's race time stays on the race clock; 0: no word (no streamed race under way, the pause menu, NFS_LAN_CLOCK=0)
float race_step(unsigned long long fields) {
    if (!on() || !g.go || !race_clocked()) return 0.0f;
    const std::uint32_t rc = ps2::ld32(game::pRaceCoordinator), state = rc ? ps2::ld32(rc) : 0u;
    if (state == 0u || state == 1u || state == 6u) return 0.0f;
    bool sure = false;
    const double now = ps2::net_clock_ms(&sure) - g_race.go_at;
    if (!sure) return 0.0f;
    Race &r = g_race;
    const double field = 1000.0 / 60.0;
    if (!r.set) r.set = true, r.local = std::max(0.0, now - field), r.rest = 0.0;
    // (the time a loop of this game takes, over about a second: 16.67 ms on a machine that keeps up, more on one that does not quite - its
    // steps are that long, so it stays ON the clock and not a steady 20 ms behind it, as measured with two games on one PC)
    if (const double took = now - r.last_now; r.steps && fields < 2 && took > 0.5 * field && took < 1.5 * field) r.period += (took - r.period) * 0.02;
    r.last_now = now;
    double off = now - r.local - field;  // (how far the game will still be behind the clock after a step of one field)
    double step = field;
    if (std::fabs(off) > 1000.0) {
        r.local += off, off = 0.0, ++r.again;
        std::fprintf(stderr, "[clock] this game's race time set to the race clock's anew (it stood, or the clock moved): %.1f s\n", r.local / 1000.0);
    } else if (fields >= 2 && fields <= 6) {
        step = field * static_cast<double>(std::min<std::uint64_t>(fields, 3));  // (a loop of 2 or 3 fields: stepped by them, the game's own rule)
    } else if (off > 1.5 * field) {
        step = 2.0 * field;  // (still over a field and a half behind: a field more)
    } else if (off < -1.5 * field) {
        step = 0.5 * field;
    } else {
        step = r.period + std::clamp(off * 0.1, -2.0, 2.0);  // (a tenth of what is left, 2 ms at most: a game at 90 % of its speed stays on the clock)
    }
    // (whole units of 1/3600 s, as the game counts; the rest carried)
    r.rest += step * 3.6;
    const double units = std::floor(r.rest);
    r.rest -= units;
    r.local += units / 3.6;
    ++r.steps, r.long_steps += step > 1.5 * field ? 1 : 0, r.off_sum += std::fabs(off), r.off_worst = std::max(r.off_worst, std::fabs(off));
    return static_cast<float>(units / 3600.0);
}

// RaceCoordinator::RequestUnPause's hook asks (lan_menu.cpp; reason 1 resume, 2 restart, 3 quit, 4 instant replay): true = not done.
// Restart is the host's alone: its round goes up, and the others follow by themselves (frame below).
bool unpause_asked(std::uint32_t reason) {
    if (!on() || reason != 2u) return false;
    if (g.mydev != 0) return true;
    ++g_round;
    std::fprintf(stderr, "[stream] the host restarts the race: round %u\n", g_round);
    return false;
}

void frame(ps2::Cpu &c) {
    if (!on()) return;
    g_cpu = &c;
    // (the lead, 2026-12-22: "Zone cam for roadblocks or police related stuff like hitting barrels is still active too") the automatic replay
    // cuts off in a LAN race, by the game's own switch (g_DisableAutoReplay, read by Car::FinishMovement); back to 0 at the race's end
    if (ps2::ld32(game::g_DisableAutoReplay) != 1u) ps2::st32(game::g_DisableAutoReplay, 1u);
    start_frame(c);
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (!world || !ps2::ld32(game::InGameFlag)) return;
    finish_frame(c);
    events_frame(c);
    {   // (the open bug of 2026-12-22, a 4 + 4 race: TheCameraLoader's count of camera shakes - release 00310370 + 0x9FC, the array's pointer behind
        // it - turned garbage during the race and DemoCameraCoordinator::Update's FindRandomCameraShake never ended: who changes it, and when)
        static std::uint32_t count = 0xFFFFFFFFu, array = 0;
        if (const std::uint32_t n = ps2::ld32(0x00310D6Cu), a = ps2::ld32(0x00310D70u); n != count || a != array) {
            if (g.step == 0) std::fprintf(stderr, "[stream] the jump cameras %u, the zone cameras %u (0: off, as in every LAN race)\n", ps2::ld32(game::TheRaceParameters + 0x44u), ps2::ld32(game::TheRaceParameters + 0x48u));
            std::fprintf(stderr, "[stream] step %u (frame %llu): the camera loader's shakes: %u at %08X (before: %u at %08X)\n", g.step, static_cast<unsigned long long>(ps2::frame_count()), n, a, count, array);
            count = n, array = a;
        }
    }
    if (g.devices - 1 > slots() && g.step % 60u == 0u) {  // the sets of puppets: to the nearest devices (d[]: a device's nearest player to one of ours)
        float d[kPlayers];
        for (int k = 0; k < g.devices; ++k) d[k] = 3.0e38f;
        for (int me = g.me; me < g.count && local(me); ++me)
            for (int k = 0; k < g.count; ++k) {
                const std::uint32_t own = car_of(me), car = !human(k) || local(k) || away(k) ? 0u : car_of(k);
                if (car && own) d[g.dev[k]] = std::min(d[g.dev[k]], (rdf(car + 0x60u) - rdf(own + 0x60u)) * (rdf(car + 0x60u) - rdf(own + 0x60u)) + (rdf(car + 0x64u) - rdf(own + 0x64u)) * (rdf(car + 0x64u) - rdf(own + 0x64u)));
            }
        for (int slot = 0; slot < slots(); ++slot)  // (a device that has a set keeps it until another is clearly nearer: 30 % in distance)
            if (g.owner[slot] >= 0 && d[g.owner[slot]] < 3.0e38f) d[g.owner[slot]] *= 0.49f;
        bool want[kPlayers] = {};
        for (int n = 0; n < slots(); ++n) {
            int best = -1;
            for (int k = 0; k < g.devices; ++k)
                if (k != g.mydev && !want[k] && d[k] < 3.0e38f && (best < 0 || d[k] < d[best])) best = k;
            if (best >= 0) want[best] = true;
        }
        for (int slot = 0; slot < slots(); ++slot)
            if (g.owner[slot] >= 0 && want[g.owner[slot]]) want[g.owner[slot]] = false;  // (has its set already)
            else g.owner[slot] = -1;
        for (int k = 0; k < g.devices; ++k)
            for (int slot = 0; want[k] && slot < slots(); ++slot)
                if (g.owner[slot] < 0) {
                    g.owner[slot] = k, want[k] = false;
                    std::fprintf(stderr, "[stream] device %d's traffic and police are shown here now (set %d: its player is among the %d nearest)\n", k + 1, slot + 1, slots());
                }
    }
    static const bool predict = [] { const char *e = std::getenv("NFS_LAN_PREDICT"); return !(e && *e == '0'); }();
    // (this player's own name: begin put the lobby's into the profile for the race's load; the race is up - the profile's own back)
    for (std::uint32_t j = 0; j < 2u; ++j) {
        if (!g.profile[j][0]) continue;
        bool same = true;
        for (std::uint32_t k = 0; k < 12u; ++k) same = same && ps2::ld8(name_at(j) + k) == g.profile[j][k];
        if (!same) {
            for (std::uint32_t k = 0; k < 12u; ++k) ps2::st8(name_at(j) + k, g.profile[j][k]);
            std::fprintf(stderr, "[stream] this player's name in the race: the lobby's; the profile's own is back\n");
        }
    }
    // A short lap (the master, 2026-12-21; ghost.cpp make_missing): the game's TrafficTeleporter places no car within 2,000 of the start line before
    // the race, so on a lap under 4,000 (Palm City Street: 2,500) World::AddTrafficCar made none of our puppet drivers' cars. Made here as the game
    // makes them (Car::Car, 0x8A0 bytes), parked at the player's place, linked into the world's car LIST only (its table is built already).
    if (world != g.made_world) {
        g.made_world = world, g.made_tried = false;
        for (std::uint32_t &m : g.made) m = 0;
    }
    if (const std::uint32_t own = car_of(g.me), drivers = ps2::ld32(game::TheRaceParameters + 0x304u); own && !g.made_tried) {
        g.made_tried = true;
        if (drivers != native::modern_memory::kDriverTable) return;
        const std::uint32_t n = std::min<std::uint32_t>(ps2::ld32(game::TheRaceParameters + 0x308u), native::modern_memory::kDriverTableEntries);
        const std::uint32_t tbl = world + (native::modern_memory::limits_on() ? 0x1730u : 0x2Cu), have = std::min<std::uint32_t>(ps2::ld32(world + 0x1Cu), 64u);
        int made = 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::uint32_t d = drivers + i * kDriverSize;
            const int number = static_cast<std::int8_t>(ps2::ld8(d + 1u)) - kTrafficPuppets;
            if (ps2::ld32(d + 8u) != kDriverTraffic || number < 0 || number >= kSlots * kStride) continue;
            bool found = false;
            for (std::uint32_t k = 0; k < have && !found; ++k)
                if (const std::uint32_t car = ps2::ld32(tbl + k * 4u)) found = ps2::ld32(car + kCarDriver) == d;
            if (found) continue;
            const ps2::Cpu saved = c;
            std::uint32_t car = 0;
            {
                ps2::NoUnwind hold;
                c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
                c.r[4].sd[0] = 0x8A0, c.r[5].sd[0] = 0, c.r[6].sd[0] = 0, c.r[7].sd[0] = 0x10;
                ps2::call(c, game::bMalloc, 32);
                car = c.r[2].w[0];
                if (car) {
                    const std::uint32_t place = native::modern_memory::kStreamScratch + 0xC0u;
                    for (std::uint32_t b = 0; b < 16u; b += 4u) ps2::st32(place + b, ps2::ld32(own + 0x60u + b));
                    c.r[4].sd[0] = static_cast<std::int32_t>(car), c.r[5].sd[0] = static_cast<std::int32_t>(d), c.r[6].sd[0] = static_cast<std::int32_t>(place), c.r[7].sd[0] = ps2::ld16(own + 0x40u + 0x364u);
                    ps2::call(c, game::Car_ctor, 32);
                }
            }
            c = saved;
            if (!car) break;
            game_call2(c, game::Car_SetMovementMode, car, 0u);
            ps2::st8(car + kCarRendering, 0), ps2::st32(car + kCarPoofed, 1u);
            const std::uint32_t last = ps2::ld32(world + 4u);  // (bTList<Car>: its head is the World's first member)
            ps2::st32(last, car), ps2::st32(world + 4u, car), ps2::st32(car, world), ps2::st32(car + 4u, last);
            g.made[number] = car, ++made;
        }
        if (made) std::fprintf(stderr, "[stream] the game placed no car for %d of the other devices' traffic / police drivers (a short lap): made here\n", made);
    }
    for (int m = 0; m < kSlots * kStride; ++m)
        if (g.made[m]) traffic_car(c, g.made[m], kTrafficPuppets + m);
    const std::uint32_t table = world + (native::modern_memory::limits_on() ? 0x1730u : 0x2Cu), cars = std::min<std::uint32_t>(ps2::ld32(world + 0x1Cu), 64u);
    for (std::uint32_t i = 0; i < cars; ++i) {
        const std::uint32_t car = ps2::ld32(table + i * 4u);
        const std::uint32_t driver = car ? ps2::ld32(car + kCarDriver) : 0u;
        if (const std::uint32_t type = driver ? ps2::ld32(driver + 8u) : 0u; type == 4u || type == 5u) {  // this device's police
            if (const std::uint32_t first = ps2::ld32(world + 0x24u); i >= first && i < first + static_cast<std::uint32_t>(kCops)) traffic_car(c, car, -1 - static_cast<int>(i - first));
            continue;
        }
        if (driver && ps2::ld32(driver + 8u) == kDriverTraffic) {
            if (static const bool log = std::getenv("NFS_LAN_LOG") != nullptr; log && g.step % 300 == 1)
                std::fprintf(stderr, "[stream] step %u traffic driver %d (table place %u): modes %u / %u, drawn %u, poofed %u, at %.1f %.1f %.1f\n", g.step,
                             static_cast<std::int8_t>(ps2::ld8(driver + 1u)), i, ps2::ld32(car + 0x20u), ps2::ld32(car + kCarMovement), ps2::ld8(car + kCarRendering),
                             ps2::ld32(car + kCarPoofed), rdf(car + 0x60u), rdf(car + 0x64u), rdf(car + 0x68u));
            traffic_car(c, car, static_cast<std::int8_t>(ps2::ld8(driver + 1u)));
            continue;
        }
        const int k = player_of(car);
        if (k < 0) continue;
        const std::uint32_t state = car + kCarState;
        if (owned(k)) {
            static CarPacket out;
            if (k == g.me) ++g.step;
            out.step = race_clocked() ? race_stamp() : g.step, out.player = static_cast<std::uint8_t>(k);
            // (this player in the game's pause menu, RaceCoordinator state 6: this device's world stands; the others go on and see the car half
            // see-through, "(paused)" over it, and pass through it - the lead's rule for a paused player, 2026-12-21)
            const std::uint32_t coordinator = ps2::ld32(game::pRaceCoordinator);
            out.pad[0] = coordinator && ps2::ld32(coordinator) == 6u ? 1 : 0;
            out.pad[1] = g_round;
            g.paused[k] = out.pad[0] != 0;
            const int bytes = 8 + pack_car(state, out.state);
            if (bytes == 8 + kPacked) ++g.packed;
            dump_state(g.step, k, car_kind(sub(k)), state);  // (NFS_LAN_DUMP: the bench's recording)
            native::lan_state::self_check(c, car);  // (NFS_LAN_SMALL_CHECK=1: the small state packed and rebuilt beside the real one)
            ps2::net_send(car_kind(sub(k)), &out, bytes);
            ++g.sent;
            continue;
        }
        // a puppet has nothing of the game's AI and no physics of its own (the lead: "stripped out in place of network streaming"), by the game's own
        // knobs: Car::SetControlMode NO_CONTROL (the NullController / NullDriver: their Think and Drive do nothing; the game puts a car back on AI at
        // the finish: taken away again) and Car::SetMovementMode NO_MOVEMENT (the NullMover: the car stays at its State, and its collision body reads
        // its place, turn and velocity from the State - CarCollisionBody::GetPosition / GetVelocity / GetRotation with PhysicsMode 0). A hit
        // (Contact::Resolve) gives both cars a physics mover made from their States, so this device's car bounces off the puppet's real mass and
        // streamed velocity; the puppet's own bounce here is dropped the next picture (its owner's device works out the real one for it).
        const auto set = [&](std::uint32_t fn) {
            const ps2::Cpu saved = c;
            {
                ps2::NoUnwind hold;
                c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
                c.r[4].sd[0] = static_cast<std::int32_t>(car), c.r[5].sd[0] = 0;
                ps2::call(c, fn, 32);
            }
            c = saved;
        };
        // (2026-12-22, the lead after the redesign's first race: "the other user's car does feel a bit heavy for me to hit or spin out ... I cannot
        // quite get fully close") A hit here made the puppet a physics car; put straight back on its owner's states it stood like a wall in this
        // device's car's way, picture after picture, until its owner's device had worked the hit out and its states came. Now it stays this
        // device's physics car for 150 ms (it gives way as a car of its mass does), then goes back to its owner's states softly (show_now, 150 ms).
        // NFS_LAN_HIT_MS=0: as before.
        static const double hit_ms = [] { const char *e = std::getenv("NFS_LAN_HIT_MS"); return e && *e ? std::atof(e) : 0.0; }();  // (OFF: the lead, 2026-12-22 night, after two races with it - "revert to when I last liked it, the one where I told you it feels heavy, that is the exact netcode I want now"; NFS_LAN_HIT_MS=150 to try it)
        static double hit_until[kPlayers] = {};
        bool local_physics = false;
        if (ps2::ld32(car + kCarMovement) != 0u) {
            // (only this device's player's hit - its car within 8 m: a puppet also gets contacts of its own here, another puppet or a wall its
            // moved-on place touches, which are its owner's to work out. The lead's three-machine race, 21:13: with every contact taken the
            // host's AI cars were uneven in 7.5 % of the pictures against the players' 2 %, "the whole thing feels the same again")
            bool mine = false;
            for (int me = g.me; me < g.count && local(me); ++me)
                if (const std::uint32_t rc = racing_car_of(me)) {
                    const std::uint32_t own = ps2::ld32(rc);
                    const float dx = rdf(own + 0x60u) - rdf(car + 0x60u), dy = rdf(own + 0x64u) - rdf(car + 0x64u), dz = rdf(own + 0x68u) - rdf(car + 0x68u);
                    mine = mine || dx * dx + dy * dy + dz * dz < 64.0f;
                }
            if (g.plain[k] && race_clocked() && hit_ms > 0.0 && (mine || hit_until[k] != 0.0)) {
                const double now = race_now();
                if (hit_until[k] == 0.0 || now > hit_until[k] + 2000.0 || now < hit_until[k] - hit_ms) hit_until[k] = now + hit_ms, ++g.hits;
                if (now < hit_until[k]) local_physics = true;
                else set(game::Car_SetMovementMode), hit_until[k] = 0.0;
            } else {
                if (g.plain[k]) ++g.hits;  // (after the first time: a hit made it a physics car)
                set(game::Car_SetMovementMode);
                g.plain[k] = true;
            }
        }
        if (ps2::ld32(car + 0x20u) != 0u) set(game::Car_SetControlMode);
        // it knocks the roadside objects over here as on its owner's device (any body with ActiveCollisionDetection, CollisionBody +0x13, does), and
        // this device's police never go after it (a pullover would write an AI driver's fields into its 12-byte NullController): its
        // tCopManager::fPursuableTimer (+0x2874 + 4 x CarIndex; the raised limits: +0x30E0) kept high
        if (const std::uint32_t body = ps2::ld32(car + 0x34u)) ps2::st8(body + 0x13u, 1);
        if (const std::uint32_t cops = ps2::ld32(game::pCopManager)) {
            const bool raised = native::modern_memory::limits_on();
            if (const std::uint32_t index = ps2::ld32(car + 8u) & 0xFFFFu; index < (raised ? 64u : 8u)) wrf(cops + (raised ? 0x30E0u : 0x2874u) + 4u * index, 1.0e9f);
        }
        static CarPacket in;
        double age = 0.0;
        const int got = ps2::net_get(g.dev[k], car_kind(sub(k)), &in, static_cast<int>(sizeof in), &age);
        const bool heard = (got == 8 + kPacked || got == 8 + kUnpacked || got == 8 + native::lan_state::kSmall) && in.player == k;
        // a paused player's car, and the car of a device that is gone (it stays where it was), are passed through: the body's collisions off
        g.paused[k] = heard && in.pad[0] != 0 && !away(k);
        if (const bool ghost = g.paused[k] || (heard && away(k)); ghost != g.ghost[k]) {
            g.ghost[k] = ghost;
            if (const std::uint32_t body = ps2::ld32(car + 0x34u)) ps2::st8(body + 0x11u, ghost ? 1 : 0);
            std::fprintf(stderr, "[stream] player %d %s\n", k + 1, ghost ? (g.paused[k] ? "is paused: its car is passed through" : "is gone: its car stays, passed through") : "is back");
        }
        if (!heard) {
            ++g.none;
            continue;
        }
        if (g.dev[k] == 0 && sub(k) == 0 && in.pad[1] != g_round) g_round = in.pad[1], g_restart = true;  // (the host began the race anew)
        if (away(k)) continue;
        if (local_physics) {
            track_local(state);
            continue;
        }
        if (in.step == g.shown[k]) ++g.stale;
        g.shown[k] = in.step;
        show_state(g.dev[k], car_kind(sub(k)), in, got, age, state);  // (where it was at its device's clock: between two real states)
        dump_state(in.step, k, car_kind(sub(k)), state, g.dev[k]);  // (NFS_LAN_DUMP: what this device shows of it)
        ++g.applied, g.age_sum += age, g.age_worst = std::max(g.age_worst, age);
    }
    if (static const bool log = std::getenv("NFS_LAN_LOG") != nullptr; log && g.step % 300 == 1)
        for (std::uint32_t i = 0; i < cars; ++i) {
            const std::uint32_t car = ps2::ld32(table + i * 4u), st = car + kCarState;
            if (player_of(car) < 0) continue;
            std::fprintf(stderr, "[stream] step %u player %d%s: at %.2f %.2f %.2f, forward %.3f %.3f %.3f, angle %d, speed %.1f, modes %u / %u\n", g.step, player_of(car) + 1,
                         owned(player_of(car)) ? " (mine)" : "", rdf(st + 0x20), rdf(st + 0x24), rdf(st + 0x28), rdf(st + 0x50), rdf(st + 0x54), rdf(st + 0x58),
                         static_cast<std::int16_t>(ps2::ld32(st + 0x364) & 0xFFFF), rdf(st + 0x384), ps2::ld32(car + 0x20), ps2::ld32(car + 0x24));
        }
    // (tests, NFS_LAN_TEST_RESTART=<ms of race>: the host restarts by itself then, once, as its Pause Menu's Restart does)
    static const double test_at = [] { const char *e = std::getenv("NFS_LAN_TEST_RESTART"); return e && *e ? std::atof(e) : 0.0; }();
    static bool tested = false;
    bool test = false;
    if (test_at > 0.0 && !tested && g.mydev == 0 && g_race.set && g_race.local > test_at) tested = test = g_restart = true, ++g_round;
    // The restart here, the game's own way and at its own safe moment: the two messages the Pause Menu's Restart comes to, QUEUED
    // (RaceCoordinator::PostMessage) - RC_REQUEST_PAUSE, and once the race stands in its pause (state 6) RC_REQUEST_UNPAUSE with the reason
    // "restart" (RCStatePauseCallback then does ChangeState(NONE) + SendMessage(RC_RESTART_RACE)). (Those two called straight from here,
    // in the middle of a step, hung the game: 2026-12-22, the first test.)
    static int restarting = 0;  // (pictures left to get it done)
    if (g_restart) g_restart = false, restarting = g.mydev != 0 || test ? 180 : 0;
    if (restarting > 0) {
        const std::uint32_t rc = ps2::ld32(game::pRaceCoordinator), state = rc ? ps2::ld32(rc) : 0u;
        const auto post = [&](std::uint32_t message, std::uint32_t value) {
            const ps2::Cpu saved = c;
            {
                ps2::NoUnwind hold;
                g.posting = true;
                c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
                c.r[4].sd[0] = static_cast<std::int32_t>(rc), c.r[5].sd[0] = static_cast<std::int32_t>(message), c.r[6].sd[0] = static_cast<std::int32_t>(value);
                ps2::call(c, game::RaceCoordinator_PostMessage, 32);
                g.posting = false;
            }
            c = saved;
        };
        if (!rc || state == 0u || state == 1u) {
            restarting = 0;  // (already at a race's beginning)
        } else if (state == 6u) {
            std::fprintf(stderr, "[stream] the host restarted the race (round %u): this device restarts too\n", g_round);
            post(6u, 2u), restarting = 0;
        } else if (restarting == 180 || restarting % 30 == 0) {
            post(5u, 0u), --restarting;
        } else if (--restarting == 0) {
            std::fprintf(stderr, "[stream] the host restarted the race (round %u): this device's race did not take a pause in 3 seconds - not restarted\n", g_round);
        }
    }
    // a joiner's Pause Menu: Restart is the host's (grayed, MENUITEM_2)
    if (g.mydev != 0 && race_paused())
        if (const std::uint32_t menu = ps2::ld32(game::pPauseMenu), hash = menu ? ps2::ld32(menu + 4u) : 0u; hash) {
            const ps2::Cpu saved = c;
            {
                ps2::NoUnwind hold;
                c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
                c.r[4].sd[0] = static_cast<std::int32_t>(0x52E039F4u), c.r[5].sd[0] = 0, c.r[6].sd[0] = static_cast<std::int32_t>(hash);
                ps2::call(c, game::GrayMenuItem, 32);
            }
            c = saved;
        }
    if (race_clocked() && g.mydev == 0 && g_race.local < 10000.0) {  // (a guest whose last "ready" records were lost still hears the start's moment)
        static ReadyPacket told;
        told.ready = 1, told.round = g_round, told.go_at = g_race.go_at;
        ps2::net_send(kKindReady, &told, static_cast<int>(sizeof told));
    }
    if (race_clocked() && g.step && g.step % 600 == 0) race_report();
    if (g.step && g.step % 600 == 0)
        std::fprintf(stderr, "[stream] traffic: %llu states of the others' traffic cars shown, %llu of their police cars, %llu hits on them here, %llu hits on ours there\n",
                     static_cast<unsigned long long>(g.traffic_shown), static_cast<unsigned long long>(g.cops_shown), static_cast<unsigned long long>(g.traffic_hit_here), static_cast<unsigned long long>(g.traffic_hits)),
        std::fprintf(stderr, "[stream] %u pictures: the others' states %llu shown, %.1f ms old on average (%.1f at worst), %llu pictures on an old one, %llu before any, %llu hits\n", g.step,
                     static_cast<unsigned long long>(g.applied), g.applied ? g.age_sum / static_cast<double>(g.applied) : 0.0, g.age_worst,
                     static_cast<unsigned long long>(g.stale), static_cast<unsigned long long>(g.none), static_cast<unsigned long long>(g.hits));
    if (g.step && g.step % 600 == 0)
        for (int k = 0; k < g.devices; ++k)
            if (double average = 0, worst = 0; k != g.mydev && ps2::net_ping(k, &average, &worst))
                std::fprintf(stderr, "[stream] device %d: the network's travel time there and back %.3f ms on average, %.3f at worst\n", k + 1, average, worst);
}

}  // namespace native::lan_stream

NFS_NATIVE(game::TrafficTeleporter_TryToTeleportCar_hook, "TrafficTeleporter::TryToTeleportCar", native::lan_stream::try_teleport);
NFS_NATIVE(game::tCopManager_RequestRoadBlock_hook, "tCopManager::RequestRoadBlock", native::lan_stream::request_roadblock);
NFS_NATIVE(game::Rocket_LaunchRocket_hook, "Rocket::LaunchRocket", native::lan_stream::launch_rocket);
NFS_NATIVE(game::DroppedBomb_LaunchBomb_hook, "DroppedBomb::LaunchBomb", native::lan_stream::launch_bomb);
NFS_NATIVE(game::tCopManager_AddSpikeStrip_hook, "tCopManager::AddSpikeStrip", native::lan_stream::add_spike_strip);
NFS_NATIVE(game::tCopManager_DeleteRoadBlockSpikeStrips_hook, "tCopManager::DeleteRoadBlockSpikeStrips", native::lan_stream::delete_spike_strips);
NFS_NATIVE(game::tBarricadeManager_CreateBarricade_hook, "tBarricadeManager::CreateBarricade", native::lan_stream::create_barricade);
NFS_NATIVE(game::tBarricadeManager_BlinkBlinkPoof_hook, "tBarricadeManager::BlinkBlinkPoof", native::lan_stream::barricade_poof);
NFS_NATIVE(game::tBarricadeManager_dtor_hook, "tBarricadeManager::~tBarricadeManager", native::lan_stream::barricade_gone);
NFS_NATIVE(game::TrafficTeleporter_DoTimestep_hook, "TrafficTeleporter::DoTimestep", native::lan_stream::teleporter);
NFS_NATIVE(game::DriverInfo_GetName_hook, "DriverInfo::GetName", native::lan_stream::get_name);
NFS_NATIVE(game::Race_AreAllPlayersFinishedRacing_hook, "Race::AreAllPlayersFinishedRacing", native::lan_stream::all_finished);
NFS_NATIVE(game::Race_SimulateRaceFinish_hook, "Race::SimulateRaceFinish", native::lan_stream::simulate_finish);
NFS_NATIVE(game::RaceCoordinator_PostMessage_hook, "RaceCoordinator::PostMessage", native::lan_stream::post_message);
