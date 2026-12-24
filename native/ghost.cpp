// The ghost car (ghost.hpp, GHOST_CAR_PLAN.md).
//
// EA's own (Race::UpdateGhostCar, GhostCarData; cut before release: SetupGhostCars is empty) is not used: it saves only when a car finishes the race, which a
// Free Run (NumLapsInRace 0) never has, keeps the body's matrix twice a second and nothing of the wheels, and shows a WorldObject, which cannot be one of our cars.
//
// Ours. The car: a TRAFFIC-typed driver of our own behind the game's six (drivers(), after FrontendDatabase::SetupCarsForRace; the way lan_stream.cpp makes its
// puppets), so the game's own loader and Car::Car make it, any car in any paint, and it is no racing car: not in the race's list, no position, no pursuit. A Car's
// type cannot change once made, so there are two when the kept ghost is another car than the player's: the ghost's, and the player's for the new best lap.
// It is stripped as a puppet (NO_CONTROL, NO_MOVEMENT, its body's collisions off) and is POOFED for the whole of the game's step: the traffic, the police and the
// teleporter pass over a poofed car. It lies far under the world too, so UpdateCarSounds never has it among the nearest (it must keep its sound object: that list calls
// every AI car's). Only from eDisplayFrame's entry (the step, the cameras and the sounds are done) to AdvanceRealTime (the picture is drawn) is it there: its State
// the recorded one, a driver block of ours with the recorded pedals (its own NullDriver has no such fields).
//
// The lap: the game's own count. RacingCar::UpdateLapCounts times a boundary's crossing to the exact tick (BoundaryCrossingTimes, 1/4000 s); [0] is the start line
// - at GO for the first lap (FakeStartlineCrossing) -, so a lap runs from one [0] to the next, and on a point-to-point road to the last boundary's.
// Samples: about 30 a second, by the world's clock, from just before the line to just after it; between two the place is blended, the turn as a quaternion.
//
// Kept a slot, layout, direction and class (as the records): <saves>/ghosts/<slot>_<layout><f|r>_<class>.ghost, written when the game saves; the save's GHST part
// has the row's setting and the list with each time (what an autosave sees change).

#include "ghost.hpp"

#include "backfire.hpp"
#include "car_classes.hpp"
#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "new_tracks.hpp"
#include "players.hpp"
#include "records.hpp"
#include "save_file.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <zlib.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace native::ghost {

namespace {

// Car (release): pCarTypeInfo +0xC, pRideInfo +0x10, MyDriver +0x14, TheControlMode +0x20, TheMovementMode +0x24, pCarDriver +0x2C, its body +0x34, State +0x40,
// RenderingEnabled +0x4A8, pRenderInfo +0x4B0, HeadlightsState +0x834, bPoofed +0x870
constexpr std::uint32_t kInfo = 0xCu, kRide = 0x10u, kMyDriver = 0x14u, kControl = 0x20u, kMovement = 0x24u, kDriver = 0x2Cu, kBody = 0x34u, kState = 0x40u, kRendering = 0x4A8u,
                        kRender = 0x4B0u, kHeadlights = 0x834u, kPoofed = 0x870u;
// CarState: GeometryPosition +0x10, Position +0x20, Velocity +0x30, BodyMatrix +0x50 (its place +0x80), WheelAngularVelocity +0x2B0, WheelAngle +0x2C0,
// WheelSuspensionHeight +0x300, WheelTouchingGround +0x310, Angle +0x364, SteeringAngle +0x366, nWheelsTouchingGround +0x37C, ForwardSpeed +0x380,
// VelocityMagnitude +0x384, CurrentGear +0x388, Throttle +0x38C, RPM +0x390
constexpr std::uint32_t kGeometry = 0x10u, kPosition = 0x20u, kVelocity = 0x30u, kMatrix = 0x50u, kPlace = 0x80u, kSpin = 0x2B0u, kAngle = 0x2C0u, kHeight = 0x300u, kTouching = 0x310u,
                        kYaw = 0x364u, kSteering = 0x366u, kOnGround = 0x37Cu, kForward = 0x380u, kSpeed = 0x384u, kGear = 0x388u, kThrottle = 0x38Cu, kRPM = 0x390u;
constexpr std::uint32_t kPedalThrottle = 0x214u, kPedalBrake = 0x218u;  // (RealDriver)
// RacingCar: pCar +0, NumLapsCompleted +9, BoundaryCrossingTimes[5] +0x24
constexpr std::uint32_t kLaps = 9u, kCrossings = 0x24u;
constexpr std::uint32_t kDriverSize = 0x18u, kDriverPlayer = 1u, kDriverTraffic = 3u, kTypeSize = 0x560u;
constexpr int kNumber = 120;  // our drivers' numbers: 120, 121 (AI racers 100 .., cops 10 .., traffic 50 .., lan_stream's 56 .. 95)
constexpr std::uint32_t kInProgress = 3u, kPaused = 6u, kStageFlyby = 1u, kStageRacing = 4u;  // (RaceCoordinator's state; the race's stage)

constexpr std::uint32_t kBlock = native::modern_memory::kGhost, kValue = kBlock, kWords = kBlock + 0x40u, kColours = kBlock + 0x30u, kPedals = kBlock + 0x400u;  // (kColours: the map's, 3 bytes a ghost; kPedals: four of 0x300)
constexpr std::uint32_t kTag = 0x47480000u;  // "GH" | the mode
constexpr std::uint32_t kNameText = 0x7F0F00A0u, kTipText = 0x7F0F00A4u, kValueText = 0x7F0F00A8u;  // (kTipText, kValueText + the mode)
// (the lead, 2026-12-21: "a 2nd best ghost car option as well ... Best Run / 2 Best with the matching descriptions") the ghosts shown: none, the best run, the two best
constexpr int kModes = 3, kRanks = 2, kCars = 4;
const char *const kModeNames[kModes] = {"Off", "Best Run", "2 Best"};
const char *const kModeTips[kModes] = {"Drive alone, with no ghost car.", "Race against the ghost of your best run on this track.", "Race against the ghosts of your best and 2nd best runs."};
// the glow (the lead's choice of three looks): see-through, half way to a colour (compose.hpp set_draw_mark: blue << 16 | green << 8 | red) - the best run in the
// yellow of EA's unused ghost marker, the 2nd best in light blue, its marker too ("make the best run ghost match the tint of the unused marker, the current one
// would be used for 2nd best, make its corresponding marker as well"). kMarks: TrackMapMarkerColour, 0x80 the full
constexpr std::uint32_t kGlow[kRanks] = {0xC000FFFFu, 0xC0FFC040u};
constexpr std::uint8_t kMarks[kRanks][3] = {{0x80, 0x80, 0x00}, {0x20, 0x60, 0x80}};

struct Sample {
    std::int32_t t;                                // 1/4000 s from the lap's start; the first is before it
    float geometry[3], position[3], place[3];
    float turn[4];                                 // the body's, a quaternion
    float angle[4], spin[4], height[4];            // the wheels
    float rpm, speed;
    std::uint16_t yaw, steering;
    std::uint8_t gear, throttle, brake, flags;     // flags: 1 the backfire burns, 2 the headlights, 0xF0 the wheels on the ground
};
static_assert(sizeof(Sample) == 120);
constexpr std::uint8_t kFlame = 1, kLamps = 2;

struct Lap {
    std::int32_t time = 0, type = -1, skin = 0;
    std::vector<Sample> samples;
};
struct Key {
    std::int32_t layout = -1;
    std::int8_t reverse = 0, cls = -1, rank = 0;  // rank: 0 the best run, 1 the 2nd best
    auto operator<=>(const Key &) const = default;
};

int g_mode = 1;                          // the row's setting (a save from before the 2nd best: on, 1)
bool g_known = false;                    // GHST was read
std::map<Key, std::int32_t> g_times;     // the save's ghosts, by their time
std::map<Key, Lap> g_unsaved;            // this session's new ones

// a run shown: which of our cars shows it, the sample before now
struct Shown {
    int car = -1;
    std::size_t at = 0;
    std::uint8_t flags = 0;
};
struct State {
    bool on = false;
    Key key;
    std::optional<Lap> best[kRanks];
    Lap now;                             // the lap being driven
    std::int32_t start = 0, laps = -1;   // its start (the world's clock), the laps completed before it
    std::uint32_t race = 0;
    std::int32_t run_best = 0;           // the best lap of this run, as it stands in the records
    std::uint32_t count = 0;             // our drivers in the table
    bool no_room = false;                // a missing car could not be made: not asked for again in this run
    std::int32_t type[kCars] = {-1, -1, -1, -1};
    std::uint32_t car[kCars] = {}, driver[kCars] = {};
    Shown shown[kRanks];
    bool held = false;
};
State g;

float ldf(std::uint32_t a) { return std::bit_cast<float>(ps2::ld32(a)); }
void stf(std::uint32_t a, float v) { ps2::st32(a, std::bit_cast<std::uint32_t>(v)); }

std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
        int r = 4;
        for (const std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        ps2::call(c, fn, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}

// --- the turn ---
void to_turn(const float (&m)[3][3], float (&q)[4]) {
    const float trace = m[0][0] + m[1][1] + m[2][2];
    if (trace > 0) {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        q[3] = 0.25f * s, q[0] = (m[1][2] - m[2][1]) / s, q[1] = (m[2][0] - m[0][2]) / s, q[2] = (m[0][1] - m[1][0]) / s;
        return;
    }
    const int i = m[0][0] > m[1][1] && m[0][0] > m[2][2] ? 0 : m[1][1] > m[2][2] ? 1 : 2, j = (i + 1) % 3, k = (i + 2) % 3;
    const float s = std::sqrt(std::max(1e-9f, 1.0f + m[i][i] - m[j][j] - m[k][k])) * 2.0f;
    q[i] = 0.25f * s, q[j] = (m[i][j] + m[j][i]) / s, q[k] = (m[i][k] + m[k][i]) / s, q[3] = (m[j][k] - m[k][j]) / s;
}
void to_rows(const float (&q)[4], float (&m)[3][3]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0][0] = 1 - 2 * (y * y + z * z), m[0][1] = 2 * (x * y + z * w), m[0][2] = 2 * (x * z - y * w);
    m[1][0] = 2 * (x * y - z * w), m[1][1] = 1 - 2 * (x * x + z * z), m[1][2] = 2 * (y * z + x * w);
    m[2][0] = 2 * (x * z + y * w), m[2][1] = 2 * (y * z - x * w), m[2][2] = 1 - 2 * (x * x + y * y);
}

// --- the files ---
constexpr char kMagic[8] = {'N', 'F', 'S', 'G', 'H', 'S', 'T', '1'};
const char *test_file() {  // NFS_GHOST_FILE=<file> (tests): this ghost, whatever the save has; a new best lap is written there at once
    static const char *const e = std::getenv("NFS_GHOST_FILE");
    return e && *e ? e : nullptr;
}
std::filesystem::path file_of(const Key &k) {
    if (test_file()) return std::string(test_file()) + (k.rank ? "2" : "");
    return std::filesystem::path(native::save_file::folder_path()) / "ghosts" /
           (std::to_string(native::save_file::slot()) + "_" + std::to_string(k.layout) + (k.reverse ? "r_" : "f_") + native::car_classes::kNames[k.cls] + (k.rank ? "_2" : "") + ".ghost");
}
// the magic, then i32 time, type, skin, u32 samples, u32 packed bytes, u32 CRC-32 of the samples; the samples, deflated
bool write_lap(const Key &k, const Lap &lap) {
    const auto *raw = reinterpret_cast<const Bytef *>(lap.samples.data());
    const uLong size = static_cast<uLong>(lap.samples.size() * sizeof(Sample));
    uLongf packed = compressBound(size);
    std::vector<Bytef> out(packed);
    if (compress2(out.data(), &packed, raw, size, 6) != Z_OK) return false;
    const std::int32_t head[6] = {lap.time, lap.type, lap.skin, static_cast<std::int32_t>(lap.samples.size()), static_cast<std::int32_t>(packed),
                                  static_cast<std::int32_t>(crc32(0, raw, static_cast<uInt>(size)))};
    const std::filesystem::path path = file_of(k), tmp = path.string() + ".tmp";
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    {
        std::ofstream f(tmp, std::ios::binary);
        f.write(kMagic, sizeof kMagic).write(reinterpret_cast<const char *>(head), sizeof head).write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(packed));
        if (!f.flush()) return false;
    }
    ps2::os::replace_file(tmp.string(), path.string());
    std::fprintf(stderr, "[ghost] %s: %.3f s, car %d, %zu samples, %lu KB\n", path.string().c_str(), lap.time / 4000.0, lap.type, lap.samples.size(), static_cast<unsigned long>(packed / 1024));
    return true;
}
std::optional<Lap> read_lap(const Key &k) {
    std::ifstream f(file_of(k), std::ios::binary);
    char magic[8];
    std::int32_t head[6];
    if (!f.read(magic, sizeof magic) || std::memcmp(magic, kMagic, sizeof magic) != 0 || !f.read(reinterpret_cast<char *>(head), sizeof head)) return std::nullopt;
    if (head[0] <= 0 || head[1] < 0 || head[1] > 255 || head[3] < 2 || head[3] > 200000 || head[4] <= 0 || head[4] > 64 << 20) return std::nullopt;
    std::vector<Bytef> packed(static_cast<std::size_t>(head[4]));
    if (!f.read(reinterpret_cast<char *>(packed.data()), head[4])) return std::nullopt;
    Lap lap{head[0], head[1], head[2], std::vector<Sample>(static_cast<std::size_t>(head[3]))};
    uLongf size = static_cast<uLongf>(lap.samples.size() * sizeof(Sample));
    const uLongf whole = size;
    if (uncompress(reinterpret_cast<Bytef *>(lap.samples.data()), &size, packed.data(), static_cast<uLong>(packed.size())) != Z_OK || size != whole ||
        crc32(0, reinterpret_cast<const Bytef *>(lap.samples.data()), static_cast<uInt>(size)) != static_cast<uLong>(static_cast<std::uint32_t>(head[5]))) {
        std::fprintf(stderr, "[ghost] %s is damaged: not used\n", file_of(k).string().c_str());
        return std::nullopt;
    }
    return lap;
}

// the save's part: "GHS1", i32 mode, u32 ghosts; each i32 layout, i32 reverse | rank << 1 | class << 8, i32 time
void know() {
    if (g_known) return;
    g_known = true, g_times.clear(), g_mode = 1;
    const auto part = native::save_file::saved("GHST", ".ghosts");
    if (!part || part->size() < 12 || std::memcmp(part->data(), "GHS1", 4) != 0) return;
    const auto word = [&](std::size_t at) { std::int32_t v; std::memcpy(&v, part->data() + at, 4); return v; };
    g_mode = std::clamp(word(4), 0, kModes - 1);
    for (std::size_t at = 12, n = 0; n < static_cast<std::size_t>(std::max(0, word(8))) && at + 12 <= part->size(); at += 12, ++n)
        if (const int cls = word(at + 4) >> 8; cls >= 0 && cls < native::car_classes::kCount) g_times[{word(at), static_cast<std::int8_t>(word(at + 4) & 1), static_cast<std::int8_t>(cls), static_cast<std::int8_t>(word(at + 4) >> 1 & 1)}] = word(at + 8);
}
const bool g_part = native::save_file::feature("GHST", []() -> std::optional<native::save_file::Bytes> {
    if (!g_known) return std::nullopt;
    for (auto it = g_unsaved.begin(); it != g_unsaved.end();) it = write_lap(it->first, it->second) ? g_unsaved.erase(it) : std::next(it);
    native::save_file::Bytes out;
    const auto put = [&](std::int32_t v) { const auto *b = reinterpret_cast<const std::uint8_t *>(&v); out.insert(out.end(), b, b + 4); };
    out.insert(out.end(), {'G', 'H', 'S', '1'});
    put(g_mode), put(static_cast<std::int32_t>(g_times.size()));
    for (const auto &[k, t] : g_times) put(k.layout), put(k.reverse | k.rank << 1 | k.cls << 8), put(t);
    return out;
}, [] { g_known = false, g_unsaved.clear(); });

std::optional<Lap> kept(const Key &k) {
    know();
    if (const auto it = g_unsaved.find(k); it != g_unsaved.end()) return it->second;
    return g_times.count(k) || test_file() ? read_lap(k) : std::nullopt;
}

int mode() {  // 0 off, else how many ghosts
    static const int forced = [] { const char *e = std::getenv("NFS_GHOST"); return e && *e ? std::clamp(std::atoi(e), 0, kModes - 1) : -1; }();  // (tests)
    know();
    return forced >= 0 ? forced : g_mode;
}

std::uint32_t player_car() {
    const std::uint32_t p = ps2::ld32(native::players::by_index());
    return p ? ps2::ld32(p + 4u) : 0;
}
std::uint32_t racing_car(std::uint32_t race, std::uint32_t car) {
    const std::uint32_t list = race + (native::modern_memory::limits_on() ? 0x12C0u : 0x624u), n = std::min(ps2::ld32(race + 0x18u), 16u);
    for (std::uint32_t i = 0; car && i < n; ++i)
        if (const std::uint32_t rc = ps2::ld32(list + 4u * i); rc && ps2::ld32(rc) == car) return rc;
    return 0;
}

Sample sample_of(std::uint32_t car, std::int32_t t) {
    const std::uint32_t st = car + kState, driver = ps2::ld32(car + kDriver);
    Sample s{};
    s.t = t;
    float rows[3][3];
    for (std::uint32_t i = 0; i < 3; ++i) {
        s.geometry[i] = ldf(st + kGeometry + 4 * i), s.position[i] = ldf(st + kPosition + 4 * i), s.place[i] = ldf(st + kPlace + 4 * i);
        for (std::uint32_t j = 0; j < 3; ++j) rows[i][j] = ldf(st + kMatrix + 16 * i + 4 * j);
    }
    to_turn(rows, s.turn);
    for (std::uint32_t i = 0; i < 4; ++i) {
        s.angle[i] = ldf(st + kAngle + 4 * i), s.spin[i] = ldf(st + kSpin + 4 * i), s.height[i] = ldf(st + kHeight + 4 * i);
        if (ps2::ld8(st + kTouching + i)) s.flags = static_cast<std::uint8_t>(s.flags | 0x10u << i);
    }
    s.rpm = ldf(st + kRPM), s.speed = ldf(st + kForward);
    s.yaw = ps2::ld16(st + kYaw), s.steering = ps2::ld16(st + kSteering);
    s.gear = static_cast<std::uint8_t>(ps2::ld32(st + kGear));
    const auto pedal = [](float v) { return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    if (driver) s.throttle = pedal(ldf(driver + kPedalThrottle)), s.brake = pedal(ldf(driver + kPedalBrake));
    if (native::backfire::burning(car)) s.flags |= kFlame;
    if (ps2::ld32(car + kHeadlights)) s.flags |= kLamps;
    return s;
}

Key ranked(int rank) {
    Key k = g.key;
    k.rank = static_cast<std::int8_t>(rank);
    return k;
}
void keep(int rank, const Lap &lap) {
    g.best[rank] = lap;
    g_times[ranked(rank)] = lap.time, g_unsaved[ranked(rank)] = lap;
    if (test_file()) write_lap(ranked(rank), lap);
}
// a lap done: into the two best runs (kept both, whatever the row says); its place 0 / 1, -1 none
int take(const Lap &lap) {
    if (!g.best[0] || lap.time < g.best[0]->time) {
        if (g.best[0]) keep(1, Lap(*g.best[0]));
        keep(0, lap);
        return 0;
    }
    if (g.best[1] && lap.time >= g.best[1]->time) return -1;
    keep(1, lap);
    return 1;
}

// the player's lap: a sample when one is due; at the line the lap is done
void record(ps2::Cpu &c, std::uint32_t rc, std::uint32_t car, std::int32_t now) {
    const std::int32_t laps = static_cast<std::int8_t>(ps2::ld8(rc + kLaps)), line = static_cast<std::int32_t>(ps2::ld32(rc + kCrossings));
    if (g.laps < 0 || laps < g.laps) g.laps = laps, g.start = line, g.now = {};
    const Sample s = sample_of(car, now - g.start);
    if (laps > g.laps) {
        std::int32_t end = line;
        if (end == g.start)  // (a point-to-point road: the start is not crossed again)
            for (std::uint32_t b = 1; b < 5; ++b) end = std::max(end, static_cast<std::int32_t>(ps2::ld32(rc + kCrossings + 4 * b)));
        Lap done = std::move(g.now);
        const Sample last = done.samples.empty() ? s : done.samples.back();
        done.samples.push_back(s);
        done.time = end - g.start;
        const std::uint32_t info = ps2::ld32(car + kInfo), ride = ps2::ld32(car + kRide);
        done.type = static_cast<std::int32_t>(ps2::ld32(info + 0x534u)), done.skin = ride ? ps2::ld8(ride + 5u) : 0;
        const bool whole = done.samples.size() > 30 && done.samples.front().t < 2000 && done.time > 0;  // (begun at the line: not a lap half recorded)
        std::fprintf(stderr, "[ghost] lap %d: %.3f s, %zu samples%s\n", laps, done.time / 4000.0, done.samples.size(),
                     whole ? "" : " (not whole)");
        // the next lap begins with the sample before the line
        g.now = {};
        for (Sample e : {last, s}) e.t += g.start - end, g.now.samples.push_back(e);
        g.start = end, g.laps = laps;
        if (whole && (!g.run_best || done.time < g.run_best)) native::records::lap(c, g.key.layout, g.key.reverse != 0, done.type, done.time, g.run_best), g.run_best = done.time;
        if (whole)
            if (const int place = take(done); place >= 0) std::fprintf(stderr, "[ghost] it is the %s run now\n", place ? "2nd best" : "best");
        return;
    }
    if (g.now.samples.size() < 60000 && (g.now.samples.empty() || s.t - g.now.samples.back().t >= 129)) g.now.samples.push_back(s);  // (every second step at 60)
}

// the two samples round t (at moves with it); false: before the first or past the last
bool find(const Lap &lap, std::int32_t t, std::size_t &at) {
    const auto &v = lap.samples;
    if (v.size() < 2 || t < v.front().t || t > lap.time) return false;
    if (at + 1 >= v.size() || v[at].t > t) at = 0;
    while (at + 2 < v.size() && v[at + 1].t <= t) ++at;
    return true;
}

void put_in_place(ps2::Cpu &c, std::uint32_t car, int k, const Lap &lap, std::int32_t t, Shown &shown) {
    const Sample &a = lap.samples[shown.at], &b = lap.samples[shown.at + 1];
    float w = b.t > a.t ? std::clamp(static_cast<float>(t - a.t) / static_cast<float>(b.t - a.t), 0.0f, 1.0f) : 0.0f;
    float away = 0;
    for (int i = 0; i < 3; ++i) away += (b.geometry[i] - a.geometry[i]) * (b.geometry[i] - a.geometry[i]);
    if (away > 25.0f * 25.0f) w = w < 0.5f ? 0.0f : 1.0f;  // (the car was put back on the road there: a jump, not a slide)
    const std::uint32_t st = car + kState;
    const auto mix = [&](float x, float y) { return x + (y - x) * w; };
    float q[4], dot = 0, len = 0, rows[3][3];
    for (int i = 0; i < 4; ++i) dot += a.turn[i] * b.turn[i];
    for (int i = 0; i < 4; ++i) q[i] = mix(a.turn[i], dot < 0 ? -b.turn[i] : b.turn[i]), len += q[i] * q[i];
    for (float &x : q) x /= std::sqrt(std::max(len, 1e-9f));
    to_rows(q, rows);
    const float seconds = static_cast<float>(std::max(1, b.t - a.t)) / 4000.0f;
    for (std::uint32_t i = 0; i < 3; ++i) {
        stf(st + kGeometry + 4 * i, mix(a.geometry[i], b.geometry[i])), stf(st + kPosition + 4 * i, mix(a.position[i], b.position[i])), stf(st + kPlace + 4 * i, mix(a.place[i], b.place[i]));
        stf(st + kVelocity + 4 * i, away > 625.0f ? 0.0f : (b.position[i] - a.position[i]) / seconds);
        for (std::uint32_t j = 0; j < 3; ++j) stf(st + kMatrix + 16 * i + 4 * j, rows[i][j]);
    }
    const Sample &n = w < 0.5f ? a : b;
    constexpr float kTurn = 6.2831853f;
    for (std::uint32_t i = 0; i < 4; ++i) {
        // the wheel's angle is kept within a turn: by its speed the whole turns between the two samples
        const float expected = 0.5f * (a.spin[i] + b.spin[i]) * seconds;
        float d = b.angle[i] - a.angle[i];
        d += kTurn * std::round((expected - d) / kTurn);
        stf(st + kAngle + 4 * i, a.angle[i] + d * w), stf(st + kSpin + 4 * i, mix(a.spin[i], b.spin[i])), stf(st + kHeight + 4 * i, mix(a.height[i], b.height[i]));
        ps2::st8(st + kTouching + i, n.flags >> (4 + i) & 1);
    }
    ps2::st32(st + kOnGround, static_cast<std::uint32_t>(std::popcount(static_cast<unsigned>(n.flags & 0xF0))));
    const auto turned = [&](std::uint16_t x, std::uint16_t y) { return static_cast<std::uint16_t>(x + static_cast<int>(static_cast<float>(static_cast<std::int16_t>(y - x)) * w)); };
    ps2::st16(st + kYaw, turned(a.yaw, b.yaw)), ps2::st16(st + kSteering, turned(a.steering, b.steering));
    stf(st + kForward, mix(a.speed, b.speed)), stf(st + kSpeed, std::fabs(mix(a.speed, b.speed)));
    stf(st + kRPM, mix(a.rpm, b.rpm)), ps2::st32(st + kGear, n.gear), stf(st + kThrottle, static_cast<float>(n.throttle) / 255.0f);
    ps2::st32(car + kHeadlights, n.flags & kLamps ? 1 : 0);
    call(c, game::CarState_CalculateWheelMatrices, {st});
    // the pedals: a driver block of ours in its place while the picture is made (after_picture puts the car's own back)
    const std::uint32_t pedals = kPedals + 0x300u * static_cast<std::uint32_t>(k);
    stf(pedals + kPedalThrottle, static_cast<float>(n.throttle) / 255.0f), stf(pedals + kPedalBrake, static_cast<float>(n.brake) / 255.0f);
    shown.flags = n.flags;
}

// our cars in the world, by their drivers' numbers
void find_cars() {
    std::fill(std::begin(g.car), std::end(g.car), 0u);
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    std::uint32_t car = world ? ps2::ld32(world) : 0;
    for (int n = 0; car && car != world && n < 96; car = ps2::ld32(car), ++n)
        if (const std::uint32_t d = ps2::ld32(car + kMyDriver))
            if (const int k = static_cast<std::int8_t>(ps2::ld8(d + 1u)) - kNumber; k >= 0 && k < kCars && ps2::ld32(d + 8u) == kDriverTraffic) g.car[k] = car;
}

// The game gave a driver of ours no car: TrafficTeleporter::PlaceNewCar puts none within 2,000 of the start line (CanPlaceCarHere, before the race), so on a lap
// under 4,000 (Palm City Street: 2,500) never one. Made as it makes them (Car::Car, 0x8A0 bytes; the model is loaded: the driver is in the table), at the player's
// place, and linked into the world's car list only: the world's car table is built already and does not need it
void make_missing(ps2::Cpu &c) {
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld), mine = player_car(), table = ps2::ld32(game::TheRaceParameters + 0x304u), count = ps2::ld32(game::TheRaceParameters + 0x308u);
    if (!mine || g.no_room || table != native::modern_memory::kDriverTable) return;
    for (std::uint32_t i = 0; i < count && i < native::modern_memory::kDriverTableEntries; ++i) {
        const std::uint32_t d = table + i * kDriverSize;
        const int k = static_cast<std::int8_t>(ps2::ld8(d + 1u)) - kNumber;
        if (k < 0 || k >= static_cast<int>(g.count) || g.car[k]) continue;
        const std::uint32_t car = call(c, game::bMalloc, {0x8A0u, 0u, 0u, 0x10u});
        if (!car) return void(g.no_room = true);
        const std::uint32_t place = kBlock + 0x20u;
        for (std::uint32_t b = 0; b < 16; b += 4) ps2::st32(place + b, ps2::ld32(mine + kState + kPosition + b));
        call(c, game::Car_ctor, {car, d, place, ps2::ld16(mine + kState + kYaw)});
        call(c, game::Car_SetMovementMode, {car, 0u});
        ps2::st8(car + kRendering, 0), ps2::st32(car + kPoofed, 1u);
        const std::uint32_t last = ps2::ld32(world + 4u);  // (bTList<Car>: its head is the World's first member)
        ps2::st32(last, car), ps2::st32(world + 4u, car), ps2::st32(car, world), ps2::st32(car + 4u, last);
        g.car[k] = car;
        std::fprintf(stderr, "[ghost] the game placed no car for driver %d (a short lap): made here\n", kNumber + k);
    }
}

}  // namespace

void drivers(ps2::Cpu &c) {
    g = State{};
    if (!native::modern_mode::on() || !native::modern_memory::limits_on() || ps2::lan_players() > 0 || ps2::net_on()) return;
    // a Free Run (RaceParameters::IsFreeRun): one player alone, a single race with no laps set
    const std::uint32_t rp = game::TheRaceParameters;
    if (ps2::ld32(rp + 0x18u) || ps2::ld32(rp + 0x1Cu) || ps2::ld32(rp + 0x20u) != 1u || ps2::ld32(rp + 0x2Cu) || ps2::ld32(rp + 0x30u) != 1u || ps2::ld32(rp + 0x34u) || ps2::ld32(rp + 0x274u) ||
        native::players::wanted_players() > 1)
        return;
    const std::uint32_t table = ps2::ld32(rp + 0x304u), count = ps2::ld32(rp + 0x308u);
    if (table != native::modern_memory::kDriverTable || count + kCars > native::modern_memory::kDriverTableEntries) return;
    std::uint32_t mine = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t d = table + i * kDriverSize;
        if (ps2::ld32(d + 8u) == kDriverPlayer && !mine) mine = d;
        if (static_cast<std::int8_t>(ps2::ld8(d + 1u)) >= kNumber) return;  // (there already)
    }
    if (!mine) return;
    const std::int32_t type = static_cast<std::int32_t>(ps2::ld32(mine + 0xCu)), track = static_cast<std::int32_t>(ps2::ld32(rp));
    std::string name;
    const std::uint32_t info = ps2::ld32(game::CarTypeInfoArray) + static_cast<std::uint32_t>(type) * kTypeSize;
    for (std::uint32_t i = 0; i < 32; ++i) {
        const char ch = static_cast<char>(ps2::ld8(info + i));
        if (!ch) break;
        name += ch;
    }
    const int cls = native::car_classes::index_of(native::car_classes::of(type, name.c_str()));
    if (cls < 0) return;  // (a police car, traffic: no class, no ghost)
    if (std::getenv("NFS_GHOST_GRID")) ps2::st32(game::SkipFE, 0);  // (tests: before_picture)
    g.key = {native::new_tracks::layout_of(track), static_cast<std::int8_t>(ps2::ld32(rp + 0xCu) != 0), static_cast<std::int8_t>(cls)};
    for (int n = 0; n < kRanks; ++n) g.best[n] = kept(ranked(n));
    const auto add = [&](std::int32_t car_type, std::uint32_t skin) {
        const std::uint32_t d = table + (count + g.count) * kDriverSize;
        for (std::uint32_t b = 0; b < kDriverSize; ++b) ps2::st8(d + b, ps2::ld8(mine + b));
        ps2::st8(d + 1u, static_cast<std::uint8_t>(kNumber + static_cast<int>(g.count))), ps2::st8(d + 4u, 0), ps2::st32(d + 8u, kDriverTraffic);
        ps2::st32(d + 0xCu, static_cast<std::uint32_t>(car_type));
        ps2::st8(d + 0x10u, 0), ps2::st8(d + 0x11u, static_cast<std::uint8_t>(skin)), ps2::st8(d + 0x12u, 0);
        g.type[g.count++] = car_type;
    };
    g.on = true;  // (with the row off too: the laps are recorded, no car is made)
    if (g.best[0]) native::records::lap(c, g.key.layout, g.key.reverse != 0, g.best[0]->type, g.best[0]->time, 0, true);  // (one driven before the records took Free Run laps)
    // the cars: one a ghost kept, and one a ghost of the player's own car (every place may go to laps of this run). Only what can be shown at once of a type
    const int most = mode();
    int own = 0;
    for (int n = 0; n < most; ++n)
        if (g.best[n]) add(g.best[n]->type, static_cast<std::uint32_t>(g.best[n]->skin)), own += g.best[n]->type == type;
    for (; own < most; ++own) add(type, ps2::ld8(mine + 0x11u));
    if (!most) return;
    ps2::st32(rp + 0x308u, count + g.count);
    std::fprintf(stderr, "[ghost] track %d%s, class %s: %d ghost(s) wanted, %u car(s)", g.key.layout, g.key.reverse ? " reversed" : "", native::car_classes::kNames[cls], most, g.count);
    for (int n = 0; n < kRanks; ++n)
        if (g.best[n]) std::fprintf(stderr, "; %s %.3f s in car %d (skin %d)", n ? "2nd best" : "best", g.best[n]->time / 4000.0, g.best[n]->type, g.best[n]->skin);
    std::fprintf(stderr, "\n");
}

std::uint32_t cars() {
    const std::uint32_t world = g.on && g.count ? ps2::ld32(game::pCurrentWorld) : 0;
    if (!world) return 0;
    std::uint32_t n = 0;
    for (std::uint32_t i = ps2::ld32(world + 0x28u), total = std::min(ps2::ld32(world + 0x1Cu), 64u); i < total; ++i)  // (TrafficCarPos .. TotalNumCars of the raised limits' table)
        if (const std::uint32_t car = ps2::ld32(world + 0x1730u + 4u * i), d = car ? ps2::ld32(car + kMyDriver) : 0; d && static_cast<std::int8_t>(ps2::ld8(d + 1u)) >= kNumber) ++n;
    return n;
}
bool is_ghost(std::uint32_t car) { return g.on && car && std::find(std::begin(g.car), std::end(g.car), car) != std::end(g.car); }

void before_picture(ps2::Cpu &c) {
    // NFS_GHOST_LEAVE=<frame>:<reason> (tests): paused at this frame and left a second later as the pause menu does, by EA's UnPauseReasonType (restart, quit ..)
    static const std::string leave = [] { const char *e = std::getenv("NFS_GHOST_LEAVE"); return std::string(e ? e : ""); }();
    if (static int step = 0; !leave.empty() && step < 2 && ps2::ld32(game::pRaceCoordinator) && ps2::frame_count() >= std::strtoull(leave.c_str(), nullptr, 10) + 60u * static_cast<unsigned>(step)) {
        const std::uint32_t reason = static_cast<std::uint32_t>(std::atoi(leave.c_str() + leave.find(':') + 1));
        call(c, game::RaceCoordinator_PostMessage, {ps2::ld32(game::pRaceCoordinator), step ? 6u : 5u, step ? reason : 0u});  // RC_REQUEST_UNPAUSE / RC_REQUEST_PAUSE
        std::fprintf(stderr, "[ghost] test: %s\n", step++ ? "left the pause" : "paused");
    }
    if (!g.on) return;
    after_picture();
    for (Shown &s : g.shown) s.car = -1;
    const std::uint32_t race = ps2::ld32(game::pCurrentRace), coordinator = ps2::ld32(game::pRaceCoordinator);
    if (!race || !coordinator || !ps2::ld32(game::InGameFlag) || !ps2::ld32(game::pCurrentWorld)) {
        std::fill(std::begin(g.car), std::end(g.car), 0u);
        g.laps = -1, g.now = {};
        return;
    }
    find_cars();
    make_missing(c);
    if (race != g.race) g.race = race, g.run_best = 0, g.laps = -1, g.now = {};
    const std::uint32_t state = ps2::ld32(coordinator), car = player_car(), rc = racing_car(race, car);
    const std::int32_t now = static_cast<std::int32_t>(ps2::ld32(game::WorldTimer));
    const bool racing = ps2::ld32(race) == kStageRacing && rc && (state == kInProgress || state == kPaused);
    if (ps2::ld32(race) != kStageRacing) g.laps = -1, g.now = {};  // (a restart: the lap begins again)
    if (racing && state == kInProgress) record(c, rc, car, now);
    static const std::int32_t late = [] { const char *e = std::getenv("NFS_GHOST_LATE"); return e ? static_cast<std::int32_t>(std::atof(e) * 4000.0) : 0; }();  // (tests: seconds behind)
    const std::int32_t when = now - g.start - late;
    // NFS_GHOST_GRID=1 (tests): a debug race (SkipFE) with the start screens and the countdown it leaves out, the player's skip posted for them
    static const bool countdown = [] { const char *e = std::getenv("NFS_GHOST_GRID"); return e && *e == '1'; }();
    if (countdown && (state == 1u || state == 2u) && ps2::frame_count() % 60u == 0u) call(c, game::RaceCoordinator_PostMessage, {coordinator, 4u, 0u});  // RC_SKIP
    // which car shows which run: one of its type not taken yet, the one already in its paint first
    int run_of[kCars] = {-1, -1, -1, -1};
    // (the lead, 2026-12-21: "make sure that the ghost car start proper from the countdown as well, because point to point runs") a point-to-point run is recorded from
    // GO on the grid: its ghost stands there from the start screens through the countdown and leaves at GO. On a lap it comes at the line, at speed, as it was
    const std::uint32_t stage = ps2::ld32(race);
    const bool grid = ps2::ld32(game::TheRaceParameters + 0x28u) != 0 && rc && stage >= kStageFlyby && stage < kStageRacing && state >= 1u && (state <= kInProgress || state == kPaused);
    std::int32_t at[kRanks] = {when, when};
    for (int n = 0; n < mode() && (grid || (racing && g.laps >= 0)); ++n) {
        if (grid && g.best[n]) at[n] = g.best[n]->samples.front().t;
        if (!g.best[n] || !find(*g.best[n], at[n], g.shown[n].at)) continue;
        int found = -1;
        for (int k = 0; k < kCars; ++k) {
            if (!g.car[k] || run_of[k] >= 0 || g.type[k] != g.best[n]->type) continue;
            const std::uint32_t ride = ps2::ld32(g.car[k] + kRide);
            if (found < 0) found = k;
            if (ride && ps2::ld8(ride + 5u) == static_cast<std::uint8_t>(g.best[n]->skin)) {
                found = k;
                break;
            }
        }
        if (found >= 0) run_of[found] = n, g.shown[n].car = found;
    }
    for (int k = 0; k < kCars; ++k) {
        const std::uint32_t ours = g.car[k];
        if (!ours) continue;
        // (a puppet: lan_stream.cpp; the countdown makes every traffic car live again)
        if (ps2::ld32(ours + kMovement) != 0u) call(c, game::Car_SetMovementMode, {ours, 0u});
        if (ps2::ld32(ours + kControl) != 0u) call(c, game::Car_SetControlMode, {ours, 0u});
        if (const std::uint32_t body = ps2::ld32(ours + kBody)) ps2::st8(body + 0x11u, 1), ps2::st8(body + 0x13u, 0);
        const int n = run_of[k];
        ps2::st8(ours + kRendering, n >= 0 ? 1 : 0);
        g.driver[k] = ps2::ld32(ours + kDriver);
        if (n >= 0) {
            const Lap &lap = *g.best[n];
            if (const std::uint32_t ride = ps2::ld32(ours + kRide); ride && ps2::ld8(ride + 5u) != static_cast<std::uint8_t>(lap.skin))
                call(c, game::Car_SwitchSkin, {ours, static_cast<std::uint32_t>(lap.skin)});
            put_in_place(c, ours, k, lap, at[n], g.shown[n]);
            ps2::st32(ours + kDriver, kPedals + 0x300u * static_cast<std::uint32_t>(k));
        }
        ps2::st32(ours + kPoofed, n >= 0 ? 0u : 1u);
    }
    if (static int said = 0; countdown && car && g.shown[0].car >= 0 && ps2::frame_count() % 15u == 0u && said++ < 24) {
        const std::uint32_t me = car + kState, it = g.car[g.shown[0].car] + kState;
        float ahead = 0, side = 0;
        for (std::uint32_t i = 0; i < 3; ++i) {
            const float d = ldf(it + kGeometry + 4 * i) - ldf(me + kGeometry + 4 * i);
            ahead += d * ldf(me + kMatrix + 4 * i), side += d * ldf(me + kMatrix + 16 + 4 * i);
        }
        std::fprintf(stderr, "[ghost] test: stage %u, %.2f s: the ghost %.2f m ahead, %.2f m left of the player\n", stage, (now - g.start) / 4000.0, ahead, side);
    }
    g.held = true;
}

void after_picture() {
    if (!g.held) return;
    g.held = false;
    for (int k = 0; k < kCars; ++k)
        if (const std::uint32_t car = g.car[k]) {
            ps2::st32(car + kDriver, g.driver[k]), ps2::st32(car + kPoofed, 1u);
            for (const std::uint32_t at : {kGeometry, kPosition, kPlace}) stf(car + kState + at + 8u, -5000.0f);  // far under the world
        }
}

// the view's camera (eView +0x38, its CurrentKey's place +0x40) stands inside this ghost: the mirror's when the two cars drive in one another, the bumper's. Not drawn
// in that view, else its inside would fill the picture with the glow
bool camera_inside(std::uint32_t render_info, std::uint32_t view) {
    const std::uint32_t camera = view ? ps2::ld32(view + 0x38u) : 0;
    if (!camera || !g.on || !render_info) return false;
    for (const Shown &s : g.shown) {
        if (s.car < 0 || ps2::ld32(g.car[s.car] + kRender) != render_info) continue;
        const std::uint32_t st = g.car[s.car] + kState;
        float d[3], in[3];
        for (std::uint32_t i = 0; i < 3; ++i) d[i] = ldf(camera + 0x40u + 4 * i) - ldf(st + kGeometry + 4 * i);
        for (std::uint32_t i = 0; i < 3; ++i) in[i] = d[0] * ldf(st + kMatrix + 16 * i) + d[1] * ldf(st + kMatrix + 16 * i + 4) + d[2] * ldf(st + kMatrix + 16 * i + 8);
        return std::fabs(in[0]) < 3.0f && std::fabs(in[1]) < 1.4f && in[2] > -0.5f && in[2] < 1.8f;  // (forward, left, up: a car and a little round it)
    }
    return false;
}

std::uint32_t draw_mark(std::uint32_t render_info) {
    if (!g.on || !render_info) return 0;
    for (int n = 0; n < kRanks; ++n)
        if (const int k = g.shown[n].car; k >= 0 && ps2::ld32(g.car[k] + kRender) == render_info) return kGlow[n];
    return 0;
}

bool flame(std::uint32_t car) {
    for (const Shown &s : g.shown)
        if (g.on && s.car >= 0 && g.car[s.car] == car) return s.flags & kFlame;
    return false;
}

// DrawMarker(TrackMap *, bVector3 *place, bVector2 *centre, ushort map angle, bVector2 *area, colour *, int layer, texture *, ushort turn [on the stack], width, height):
// asked for the player's own dot, the ghosts' are drawn first, the best run's in EA's own ghost colour (its TrackMapMarkerInfo[5], never used), each turned by its own heading
bool map_marker(ps2::Cpu &c) {
    static bool busy = false;
    if (busy || !g.on) return false;
    const std::uint32_t mine = player_car();
    if (!mine || c.r[5].w[0] != mine + kState + kPosition) return false;
    for (int n = kRanks - 1; n >= 0; --n) {  // (the best's over the 2nd best's)
        const int k = g.shown[n].car;
        if (k < 0) continue;
        const auto heading = [](std::uint32_t car) { return static_cast<std::int32_t>(std::lround(std::atan2(ldf(car + kState + kMatrix + 4), ldf(car + kState + kMatrix)) * 10430.378f)); };
        const std::uint32_t sp = c.r[29].w[0], turn = ps2::ld32(sp);
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            busy = true;
            const std::uint32_t ours = (sp - 0x1000u) & ~15u;
            for (std::uint32_t b = 0; b < 0x20u; b += 4) ps2::st32(ours + b, ps2::ld32(sp + b));
            if (turn) ps2::st32(ours, (turn + static_cast<std::uint32_t>(heading(mine) - heading(g.car[k]))) & 0xFFFFu);
            c.r[29].sd[0] = static_cast<std::int32_t>(ours);
            c.r[5].sd[0] = static_cast<std::int32_t>(g.car[k] + kState + kPosition);
            c.r[9].sd[0] = static_cast<std::int32_t>(kColours + 3u * static_cast<std::uint32_t>(n));
            for (std::uint32_t b = 0; b < 3; ++b) ps2::st8(kColours + 3u * static_cast<std::uint32_t>(n) + b, kMarks[n][b]);
            ps2::call(c, game::TrackMap_DrawMarker, 32);
            busy = false;
        }
        c = saved;
    }
    return false;
}

// --- the row ---
namespace {
bool g_caps = false;
std::string guest_string(std::uint32_t at) {
    std::string s;
    for (std::uint32_t i = 0; at && i < 0x40u; ++i) {
        const char ch = static_cast<char>(ps2::ld8(at + i));
        if (!ch) break;
        s += ch;
    }
    return s;
}
std::uint32_t put(std::uint32_t line, std::string s, bool caps) {
    const std::uint32_t at = kWords + 0x40u * line;
    if (caps)
        for (char &ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    for (std::uint32_t i = 0; i < 0x40u; ++i) ps2::st8(at + i, i < s.size() && i < 0x3Fu ? static_cast<std::uint8_t>(s[i]) : 0);
    return at;
}
bool row_on() { return native::modern_mode::on() && native::modern_memory::limits_on() && native::players::wanted_players() <= 1; }
}  // namespace

// RaceSetupBaseClass::BuildMenu's entry: one more row on "Free Run Setup" (lan_setup.cpp build_menu has the item's shape)
void build_menu(ps2::Cpu &c) {
    if (!row_on() || guest_string(c.r[5].w[0]) != "Free Run Setup" || ps2::ld32(game::Fred + 0x10734u) != 1u) return;
    const std::uint32_t head = c.r[4].w[0] + 4u, first = ps2::ld32(head);
    if (!first || first == head) return;
    know();
    const std::string label = guest_string(call(c, game::GetTranslatedString, {ps2::ld32(first + 0x10u)}));
    g_caps = !label.empty() && std::none_of(label.begin(), label.end(), [](char ch) { return std::islower(static_cast<unsigned char>(ch)); });
    const std::uint32_t item = call(c, game::bMalloc, {0x2Cu, 0u, 0u, 0x10u});
    if (!item) return;
    for (std::uint32_t i = 0; i < 0x2Cu; i += 4) ps2::st32(item + i, 0);
    ps2::st32(kValue, kTag | static_cast<std::uint32_t>(g_mode));
    ps2::st32(item + 0x10u, kNameText), ps2::st32(item + 0x14u, kValue);
    for (std::uint32_t i = 0; i < 0x10u; i += 4) ps2::st32(item + 0x18u + i, ps2::ld32(first + 0x18u + i));
    ps2::st32(item + 0x1Cu, game::RaceSetupBaseClass_MaybeChangeOpponentGrid), ps2::st32(item + 0x24u, game::RaceSetupBaseClass_RefreshOpponentGrid);
    ps2::st32(item + 0x28u, kTipText + static_cast<std::uint32_t>(g_mode));
    const std::uint32_t last = ps2::ld32(head + 4u);
    ps2::st32(last, item), ps2::st32(head + 4u, item), ps2::st32(item, head), ps2::st32(item + 4u, last);
}
bool change(ps2::Cpu &c) {
    if (c.r[6].w[0] != kValue || !row_on()) return false;
    g_mode = (g_mode + (static_cast<std::int32_t>(c.r[5].w[0]) < 0 ? kModes - 1 : 1)) % kModes;
    ps2::st32(kValue, kTag | static_cast<std::uint32_t>(g_mode));
    // the description goes with the value: the item's own (its ToolTip, shown when the row is come to again), and the one on the screen now (mBlurbyText +0x154)
    const std::uint32_t self = c.r[4].w[0], head = self + 4u, tip = kTipText + static_cast<std::uint32_t>(g_mode);
    int guard = 0;
    for (std::uint32_t at = ps2::ld32(head); at && at != head && guard < 16; at = ps2::ld32(at), ++guard)
        if (ps2::ld32(at + 0x14u) == kValue) ps2::st32(at + 0x28u, tip);
    call(c, game::tAnimatedBlurb_NewText, {self + 0x154u, tip});
    c.r[2].sd[0] = 1;
    return true;
}
bool refresh(ps2::Cpu &c) {
    const std::uint32_t value = c.r[5].w[0];
    if ((value & 0xFFFF0000u) != kTag || !row_on()) return false;
    call(c, game::FlailerSetLanguageID, {ps2::ld32(c.r[4].w[0]), c.r[6].w[0], kValueText + (value & 3u)});
    return true;
}
std::uint32_t text(ps2::Cpu &, std::uint32_t id) {
    if (id == kNameText) return put(0, "Ghost Car", g_caps);
    if (id >= kTipText && id < kTipText + kModes) return put(1u + (id - kTipText), kModeTips[id - kTipText], false);
    if (id >= kValueText && id < kValueText + kModes) return put(4u + (id - kValueText), kModeNames[id - kValueText], g_caps);
    return 0;
}

}  // namespace native::ghost
