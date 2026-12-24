// H48a (MODERN_MODE_PLAN step 4): more main memory. The runtime gives the game ram_size() bytes (ps2/memory.hpp: 32 MB as
// the PS2; PS2_RAM_MB=64|128, NFS_MODE=modern: 128 by default): the kernel's top of memory, so crt0's SetupThread(gp, -1,
// 0x4000) puts the stack at its top and SetupHeap(_end, -1) lets malloc (newlib sbrk -> EndOfHeap) grow up to it.
// The game takes its main heap (bMemory's "Main Pool", MemoryPool[0], where bMalloc's pool 0 allocations come from) as one
// malloc in bInitPlatformMemory (0x00250968) of GetPS2HeapSize() - 0x10000 bytes, and GetPS2HeapSize (0x002508C8) is
// 0x1CCB8C4 - mallinfo().uordblks + mallinfo().fordblks: a constant made for 32 MB. With more memory it answers that
// plus the memory above 32 MB, so the main pool grows by all of it (the stack, 16 KB, and the kernel's 4 KB stay above).
// With 32 MB (Original): the game's own code, nothing changed.

#include "modern_memory.hpp"
#include "lan_stream.hpp"
#include "exact_math.hpp"
#include "events.hpp"
#include "game/game.hpp"
#include "modern_mode.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdlib>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace native::modern_memory {

namespace {

constexpr std::uint32_t kGetPS2HeapSize = game::GetPS2HeapSize, kInitWithDefaults = game::RaceParameters_InitWithDefaults, kCalculateRacerPositions = game::CalculateRacerPositions;
constexpr std::uint32_t kTrackPathCoordinateCtor = game::TrackPathCoordinate_ctor;  // TrackPathCoordinate(TrackPathCoordinate*, bVector2 const*)
constexpr std::uint32_t kTopologyCtor = game::TopologyCoordinate_ctor, kTopologyDtor = game::TopologyCoordinate_dtor, kGetElevation = game::TopologyCoordinate_GetElevation;
constexpr std::uint32_t kCreateCop = game::tCopManager_CreateCop;
constexpr std::uint32_t kPs2Ram = 32u << 20;
bool g_reentry = false;  // our own call of GetPS2HeapSize: let the game's code run
bool g_reentry_defaults = false;
bool g_reentry_positions = false;
bool g_reentry_cop = false;

float ldf(std::uint32_t a) { return std::bit_cast<float>(ps2::ld32(a)); }
void stf(std::uint32_t a, float v) { ps2::st32(a, std::bit_cast<std::uint32_t>(v)); }

void set_flag() {  // the toggles' switch (eerecomp --toggles: native/toggles.txt)
    if (limits_on()) ps2::st16(kLimitsFlag, kLimitsMagic);
}

// int GetPS2HeapSize(void)
bool get_ps2_heap_size(ps2::Cpu &c) {
    if (g_reentry || ps2::ram_size() <= kPs2Ram) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry = true;
        ps2::call(c, kGetPS2HeapSize, 32);
        g_reentry = false;
    }
    c.r[31] = ra;
    // (with the raised limits: the top 2 MB below the stack stay out of the heap, the reserve for the moved tables)
    const std::uint32_t game = c.r[2].w[0], extra = ps2::ram_size() - kPs2Ram - (limits_on() ? 2u << 20 : 0u);
    set_flag();
    c.r[2].sd[0] = static_cast<std::int32_t>(game + extra);
    static bool told = false;
    if (!told) {
        told = true;
        std::fprintf(stderr, "[mem] the game's main heap: %.1f MB (the PS2's: %.1f MB)\n", static_cast<double>(game + extra) / 1048576.0,
                     static_cast<double>(game) / 1048576.0);
    }
    return true;
}

// RaceParameters::InitWithDefaults(RaceParameters*) (0x001E9968): sets pDriverInfoTable (+0x304) to the game's
// DriverInfoTable[14] (0x312288) and zeroes it; with the raised limits the pointer goes to kDriverTableEntries entries in the
// reserve instead (zeroed the same way). Every reader uses the pointer (H48b row 1). The release (H61): RaceParameters
// grew a word at its end (+0x310), the pointer and the table (0x31ABB0, the same 14 x 0x18) as the beta: the same wrapper.
bool init_with_defaults(ps2::Cpu &c) {
    if (g_reentry_defaults || !limits_on()) return false;
    const std::uint32_t self = c.r[4].w[0];
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_defaults = true;
        ps2::call(c, kInitWithDefaults, 32);
        g_reentry_defaults = false;
    }
    c.r[31] = ra;
    std::memset(ps2::g_ram + kDriverTable, 0, kDriverTableEntries * 0x18u);
    ps2::st32(self + 0x304, kDriverTable);
    set_flag();
    return true;
}

// bNewSlotPool(int slot_size, int num_slots, char const *debug_name, int memory_pool) (0x00250FE0): with the raised
// limits, the pools that hold one item per car get room for kMaxCars cars (H48b rows 4, 6, 7); the game's code makes them
struct PoolSize {
    const char *name;
    std::uint32_t slots;
};
// (2026-11-18) eLightFlareSlotPool: GT4 cars get a light flare for every lamp GT4 has (gt3_body.cpp add_lamp_flares), up to
// 6 head and 6 brake lamps a car, 16 cars; (H109) EventNodeSlotPool: joystick handlers, 17 a RealDriver, 4 players
constexpr PoolSize kPools[] = {{"CarCollisionBodySlotPool", 64}, {"CopSlotPool", 32}, {"PursuitSlotPool", 16}, {"AIActionSlotPool", 64},
                               {"eLightFlareSlotPool", 1024}, {"EventNodeSlotPool", 192}};

bool new_slot_pool(ps2::Cpu &c) {
    if (!limits_on()) return false;
    char name[40] = {};
    for (std::uint32_t i = 0; i + 1 < sizeof name; ++i) {
        name[i] = static_cast<char>(ps2::ld8(c.r[6].w[0] + i));
        if (!name[i]) break;
    }
    for (const PoolSize &p : kPools)
        if (std::strcmp(name, p.name) == 0 && c.r[5].w[0] < p.slots) {
            std::fprintf(stderr, "[limits] %s: %u -> %u slots\n", name, c.r[5].w[0], p.slots);
            c.r[5].sd[0] = static_cast<std::int32_t>(p.slots);
        }
    return false;  // the game's bNewSlotPool makes it
}

// CalculateRacerPositions(int num_racers, RacerStartLocation* locs) (0x00149E80): the grid. The game takes the track's
// "ForwardStartingPosition" / "BackwardStartingPosition" markers (Param 0..n-1, 8 on the tracks) when there are at least
// num_racers of them; otherwise every place comes from a generic fallback (100 m + 17 m a row along the track path from its
// beginning, +-3 m): asked for 16 places (InitCars with the raised limits, toggles.txt) that put the whole grid off the road
// (the lead's 08:10 test: the player in a grass ditch). With the raised limits and more than 8 places: the game's own
// code for the first 8 (the markers, exactly as in Original), then each further place i behind place i - 2 (its column)
// by that column's last row gap, walked back against the track path's direction (TrackPathCoordinate's PathDirection,
// the race direction, in 2 m steps, so the column follows the road's curve with its lateral offset), and its height from
// the game's TopologyCoordinate::GetElevation as the game does for its own places. RacerStartLocation = bVector3 + pad
// (0x10). Load time only.
struct Place {
    std::uint32_t x = 0, y = 0, path[8] = {};  // the place's bits; its TrackPathCoordinate (+0 .. +0x1C)
    std::uint16_t angle = 0;
    bool ours = false;  // its heading and place on the lap are ours, not what the game finds at the place from above
};
std::vector<Place> g_places;
bool calculate_racer_positions(ps2::Cpu &c) {
    if (g_reentry_positions || !limits_on()) return false;
    const int n = static_cast<int>(c.r[4].w[0]);
    if (n <= 8) return false;
    const std::uint32_t locs = c.r[5].w[0];
    const ps2::Reg128 ra = c.r[31];
    ps2::NoUnwind hold;
    // the game's own places 1..8
    g_reentry_positions = true;
    c.r[4].sd[0] = 8;
    ps2::call(c, kCalculateRacerPositions, 32);
    g_reentry_positions = false;
    // (the lead 2026-12-17: the last car under Coastal Parklands' overpass, across the road and 35 % round the lap) Each column is followed
    // along the path from its first car, step by step: the path found afresh at a place, seen from above, can be the road crossing over it
    const std::uint32_t tcs[2] = {kScratch, kScratch + 0x30u}, vec = kScratch + 0x60u, terrain = kScratch + 0x70u, topo = kScratch + 0x100u;  // 0x28, 0x10, 4, 0x2C0 bytes
    const auto path = [&](std::uint32_t fn, std::uint32_t tc, float x, float y) {
        stf(vec, x), stf(vec + 4, y);
        c.r[4].sd[0] = static_cast<std::int32_t>(tc);
        c.r[5].sd[0] = static_cast<std::int32_t>(vec);
        ps2::call(c, fn, 32);
    };
    c.r[4].sd[0] = static_cast<std::int32_t>(topo);
    ps2::call(c, kTopologyCtor, 32);
    const auto ground = [&](float x, float y, float z, std::uint32_t &type) {
        stf(vec, x), stf(vec + 4, y), stf(vec + 8, z), ps2::st32(terrain, 0);
        c.r[4].sd[0] = static_cast<std::int32_t>(topo);
        c.r[5].sd[0] = static_cast<std::int32_t>(vec);
        c.r[6].sd[0] = static_cast<std::int32_t>(terrain);
        c.r[7].sd[0] = 0;
        c.r[8].sd[0] = 0;
        ps2::call(c, kGetElevation, 32);
        type = ps2::ld32(terrain);
        return std::bit_cast<float>(c.f[0]);
    };
    // a car's width of road there (TerrainType: road, dirt road, puddle, boardwalk, cobblestone, rough road, leaves, autumn road), at the height of the car in front
    // (ground under it first: over none GetElevation answers the last it found - Tropical's last two stood behind the rail of a bend)
    const auto road = [&](float x, float y, float dx, float dy, float near_z, float reach, float room, float &z) {
        for (const auto &[along, side] : {std::pair{2.2f, room}, {2.2f, -room}, {-2.2f, room}, {-2.2f, -room}, {0.0f, 0.0f}}) {
            const float px = x + dx * along - dy * side, py = y + dy * along + dx * side;
            stf(vec, px), stf(vec + 4, py);
            c.r[4].sd[0] = static_cast<std::int32_t>(topo);
            c.r[5].sd[0] = static_cast<std::int32_t>(vec);
            ps2::call(c, game::TopologyCoordinate_HasTopology, 32);
            if (!c.r[2].w[0]) return false;
            std::uint32_t type = 0;
            z = ground(px, py, near_z, type);
            if (!(type < 32u && 0x08AC001Au >> type & 1u) || std::abs(z - near_z) > reach) return false;
        }
        return true;
    };
    g_places.assign(static_cast<std::size_t>(n), {});
    for (int i = 0; i < n; ++i) {
        const std::uint32_t tc = tcs[i & 1], dst = locs + static_cast<std::uint32_t>(i) * 0x10u, src = dst - 0x20u;
        Place &place = g_places[static_cast<std::size_t>(i)];
        if (i < 2) {
            path(kTrackPathCoordinateCtor, tc, ldf(dst), ldf(dst + 4));
            continue;
        }
        const float sx = ldf(src), sy = ldf(src + 4), sz = ldf(src + 8);
        float dx = ldf(tc + 0x18), dy = ldf(tc + 0x1C);
        if (i < 8) {  // the game's (or the editor's) place: followed, and turned only where the path found afresh is another road
            const float x = ldf(dst), y = ldf(dst + 4), far = native::exact::hypot(x - sx, y - sy);
            const int steps = 1 + static_cast<int>(far / 2.0f);
            for (int k = 1; k <= steps; ++k) {
                const float f = static_cast<float>(k) / static_cast<float>(steps);
                path(game::TrackPathCoordinate_UpdatePosition, tc, sx + (x - sx) * f, sy + (y - sy) * f);
            }
            dx = ldf(tc + 0x18), dy = ldf(tc + 0x1C);
            const std::uint32_t fresh = kScratch + 0x80u;
            path(kTrackPathCoordinateCtor, fresh, x, y);
            place.ours = ldf(fresh + 0x18) * dx + ldf(fresh + 0x1C) * dy < 0.9f;
        } else {
            const std::uint32_t ahead = src - 0x20u, beside = dst - 0x10u;
            float gap = native::exact::hypot(ldf(ahead) - sx, ldf(ahead + 4) - sy);
            if (!(gap >= 3.0f && gap <= 30.0f)) gap = 8.0f;
            std::uint32_t start[10];
            for (std::uint32_t k = 0; k < 10; ++k) start[k] = ps2::ld32(tc + 4u * k);
            float x = sx, y = sy, z = sz;
            const auto back = [&](float left) {
                for (std::uint32_t k = 0; k < 10; ++k) ps2::st32(tc + 4u * k, start[k]);
                x = sx, y = sy, dx = ldf(tc + 0x18), dy = ldf(tc + 0x1C);
                while (left > 0.0f) {
                    const float s = left < 2.0f ? left : 2.0f;
                    x -= dx * s, y -= dy * s, left -= s;
                    path(game::TrackPathCoordinate_UpdatePosition, tc, x, y);
                    const float nx = ldf(tc + 0x18), ny = ldf(tc + 0x1C);
                    if (nx * dx + ny * dy > 0.8f) dx = nx, dy = ny;  // (a road does not turn 37 degrees in 2 m: past the path's end)
                }
            };
            // on the road: straight behind, else the least step to the side that is; a narrower row where a whole one finds none
            bool found = false;
            for (const auto &[part, room] : {std::pair{1.0f, 2.0f}, {0.8f, 2.0f}, {1.0f, 1.1f}, {0.65f, 1.1f}}) {
                back(std::max(gap * part, std::min(gap, 5.5f)));
                const float bx = x, by = y;
                for (int k = 0; k <= 48 && !found; ++k) {
                    const float side = 0.25f * static_cast<float>((k + 1) / 2) * (k & 1 ? 1.0f : -1.0f);
                    const float px = bx - dy * side, py = by + dx * side;
                    if (k && std::abs((px - ldf(beside)) * -dy + (py - ldf(beside + 4)) * dx) < 3.5f && native::exact::hypot(px - ldf(beside), py - ldf(beside + 4)) < 6.0f) continue;
                    if (road(px, py, dx, dy, sz, 1.5f + 0.35f * gap, room, z)) x = px, y = py, found = true;
                }
                if (found) break;
            }
            if (!found) {
                back(gap);
                std::uint32_t type = 0;
                z = ground(x, y, sz, type);
                std::fprintf(stderr, "[limits] grid: no road found for place %d (%.1f %.1f, ground type %u): left straight behind the car in front\n", i + 1, static_cast<double>(x), static_cast<double>(y), type);
            }
            path(game::TrackPathCoordinate_UpdatePosition, tc, x, y);
            stf(dst, x), stf(dst + 4, y), stf(dst + 8, z);
            place.ours = true;
        }
        place.x = ps2::ld32(dst), place.y = ps2::ld32(dst + 4);
        place.angle = static_cast<std::uint16_t>(std::lround(std::atan2(dy, dx) * 10430.378f));
        for (std::uint32_t k = 0; k < 8; ++k) place.path[k] = ps2::ld32(tc + 4u * k);
        place.path[0] = place.x, place.path[1] = place.y;
        place.path[6] = std::bit_cast<std::uint32_t>(dx), place.path[7] = std::bit_cast<std::uint32_t>(dy);
    }
    c.r[4].sd[0] = static_cast<std::int32_t>(topo);
    c.r[5].sd[0] = 2;
    ps2::call(c, kTopologyDtor, 32);
    c.r[31] = ra;
    static bool told = false;
    if (!told) {
        told = true;
        std::fprintf(stderr, "[limits] grid: %d places (the track's 8 + %d along the road behind them)\n", n, n - 8);
    }
    if (std::getenv("NFS_AI_LOG"))  // every place, as computed
        for (int i = 0; i < n; ++i) {
            const std::uint32_t at = locs + static_cast<std::uint32_t>(i) * 0x10u;
            const Place &q = g_places[static_cast<std::size_t>(i)];
            std::fprintf(stderr, "[grid] place %2d: %.1f %.1f %.1f, %s %.0f deg, %.3f round the lap\n", i + 1, static_cast<double>(ldf(at)), static_cast<double>(ldf(at + 4)), static_cast<double>(ldf(at + 8)),
                         q.ours ? "ours" : "the game's", static_cast<double>(static_cast<std::int16_t>(q.angle)) * 360.0 / 65536.0, static_cast<double>(std::bit_cast<float>(q.path[4])));
        }
    return true;
}

// Car::Car(Car *this, DriverInfo *, bVector3 *start_coord, bAngle start_angle): a car put at one of the grid's places takes the place's own
// heading, and its place on the lap (TheTrackPathCoordinate +0x7E0) once it is made: the laps and the race position count from there
bool car_ctor(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry || g_places.empty() || !limits_on()) return false;
    const std::uint32_t at = c.r[6].w[0], x = ps2::ld32(at), y = ps2::ld32(at + 4);
    const auto place = std::find_if(g_places.begin(), g_places.end(), [&](const Place &p) { return p.ours && p.x == x && p.y == y; });
    if (place == g_places.end()) return false;
    const std::uint32_t car = c.r[4].w[0];
    const ps2::Reg128 ra = c.r[31];
    c.r[7].sd[0] = place->angle;
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::Car_ctor, 32);
        reentry = false;
    }
    c.r[31] = ra;
    for (std::uint32_t k = 0; k < 8; ++k) ps2::st32(car + 0x7E0u + 4u * k, place->path[k]);
    return true;
}

// AICarController::Think(float delta_seconds) (0x0018F0E0): each frame one AI racer gets the full think (its nearby cars,
// a new action, the points to drive, the boost): the one at CarTable[AICarPos + WorldLoopCounter % 8], so every AI every
// 8 frames. With more than 8 AI the ones at table places 8.. never had a turn (H48c, the lead: the back 8 circled near the
// start, their nearby list empty, boost / gear / route point frozen; the release's Think picks the same way, H61). With
// the raised limits: an AI at table place 8 + k
// also gets its turn in the frame of place k (two a frame, each still every 8 frames): for its call the table's place k
// holds it, then is put back. World::CarTable is at +0x1730 with the raised limits (toggles.txt); WorldLoopCounter sdata.
constexpr std::uint32_t kThink = game::AICarController_Think, kWorldLoopCounter = game::WorldLoopCounter, kCurrentWorldPtr = game::pCurrentWorld, kCarTable = 0x1730u;
bool g_reentry_think = false;

bool ai_think(ps2::Cpu &c) {
    if (g_reentry_think) return false;
    if (native::lan_stream::on() && native::lan_stream::puppet(ps2::ld32(c.r[4].w[0]))) return true;  // another player's car: no AI of this device thinks for it
    if (!limits_on()) return false;
    const std::uint32_t ctrl = c.r[4].w[0], car = ps2::ld32(ctrl);
    const std::uint32_t world = ps2::ld32(kCurrentWorldPtr);
    if (!car || !world) return false;
    const std::int32_t ai_pos = static_cast<std::int32_t>(ps2::ld32(world + 0x20)), cop_pos = static_cast<std::int32_t>(ps2::ld32(world + 0x24));
    const std::int32_t loop = static_cast<std::int32_t>(ps2::ld32(kWorldLoopCounter));
    const std::int32_t slot = loop - (loop < 0 ? loop + 7 : loop) / 8 * 8;  // as the game: the remainder of a division by 8
    const std::int32_t extra = ai_pos + slot + 8;  // the place 8 later shares the turn
    if (slot < 0 || extra >= cop_pos || ps2::ld32(world + kCarTable + static_cast<std::uint32_t>(extra) * 4u) != car) return false;
    const std::uint32_t at = world + kCarTable + static_cast<std::uint32_t>(ai_pos + slot) * 4u, front = ps2::ld32(at);
    ps2::st32(at, car);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_think = true;
        ps2::call(c, kThink, 32);
        g_reentry_think = false;
    }
    ps2::st32(at, front);
    c.r[31] = ra;
    return true;
}

// FlailerTextChunk::SetString(FlailerTextChunk*, char const*) (0x00140C10): the HUD with more than 9 racers. Each text
// chunk of the HUD data holds MaxChars (+0x54) characters (with the NUL) in its String (+0x64), and SetString cuts the
// rest: the race total "/16" (chunk 0x84BB420F, made for "/8") showed "/1". With the raised limits (Modern):
// - a number ("/16", "16") that would be cut gets MaxChars raised up to the room the chunk really has (its bChunk's
//   size, at chunk - 4, past +0x64), never past it;
// - the live split list (Player::RenderHud's call at 0x17E4A0) writes a place as one character '0' + place: places 10..16
//   came out as ':' .. '@' (the '<' '>' '?' the master saw): written "10".."16" (in the reserve's scratch);
// - the big race position (chunk 0x004E27A0, right-justified, the "th" chunk right of it) keeps its full scale with two
//   digits: the second digit takes exactly one more digit's room to the left (the lead, 2026-11-09: the half scale
//   squeezed "16" into one digit's footprint); that ran off the screen's left edge: hud_layout.cpp moves it when drawn (2026-12-18);
// - the live split list's swatch box stays as the HUD data has it (the lead: H67 / H71's widened box reverted).
// Original: the game's code (the hook returns at once).
bool g_reentry_set_string = false;

bool set_string(ps2::Cpu &c) {
    native::events::s1_set_string(c);  // (M-102) S1's box: "S1" (Modern mode's event tree; nothing otherwise)
    if (g_reentry_set_string || !limits_on()) return false;
    const std::uint32_t chunk = c.r[4].w[0];
    std::uint32_t str = c.r[5].w[0];
    if (!chunk || !str) return false;
    char text[24] = {};
    std::uint32_t len = 0;
    for (; len + 1 < sizeof text; ++len) {
        text[len] = static_cast<char>(ps2::ld8(str + len));
        if (!text[len]) break;
    }
    if (c.r[31].w[0] == game::Player_RenderHud_at_D70 && len == 1 && text[0] >= ':' && text[0] <= '@') {  // the live split list's place
        const int place = text[0] - '0';
        const std::uint32_t buf = kScratch + 0x400u;
        ps2::st8(buf, static_cast<std::uint8_t>('0' + place / 10));
        ps2::st8(buf + 1, static_cast<std::uint8_t>('0' + place % 10));
        ps2::st8(buf + 2, 0);
        c.r[5].sd[0] = static_cast<std::int32_t>(buf);
        str = buf, len = 2;
        text[0] = static_cast<char>('0' + place / 10), text[1] = static_cast<char>('0' + place % 10), text[2] = 0;
    }
    bool number = len > 0;
    for (std::uint32_t i = 0; i < len; ++i) number = number && ((text[i] >= '0' && text[i] <= '9') || text[i] == '/');
    if (number) {
        const std::uint32_t max_chars = ps2::ld32(chunk + 0x54), room = ps2::ld32(chunk - 4) - 0x64u;
        if (len + 1 > max_chars && len + 1 <= room && room <= 64) ps2::st32(chunk + 0x54, len + 1);
    }
    return false;  // the game's SetString
}

// tCopManager::CreateCop(tCopManager*, DriverInfo*, bool) (0x00221B28): a line per cop made, so a run shows the cops
// (the master: not visible in pictures with the player at the start).
bool create_cop(ps2::Cpu &c) {
    if (g_reentry_cop || !limits_on()) return false;
    const std::uint32_t self = c.r[4].w[0];
    const bool player = (c.r[6].w[0] & 0xFF) != 0;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_cop = true;
        ps2::call(c, kCreateCop, 32);
        g_reentry_cop = false;
    }
    c.r[31] = ra;
    std::fprintf(stderr, "[limits] cop made%s: %u cops (%u AI) of the race's %d (TheRaceParameters.nMaxCops)\n", player ? " (the player's)" : "",
                 ps2::ld32(self + 8), ps2::ld32(self + 4), static_cast<int>(ps2::ld32(game::TheRaceParameters + 0x25Cu)));
    return true;
}

}  // namespace

bool limits_on() {
    // the raised limits (H48c): Modern mode with 128 MB (the reserve's addresses are made for it); both builds (H61: the
    // release's switched instructions in native/toggles_nfshp2release.txt, scripts/release_toggles.py)
    static const bool on = [] {
        const bool v = native::modern_mode::on() && ps2::ram_size() == (128u << 20);
        if (v) std::fprintf(stderr, "[limits] Modern mode: raised limits on (reserve 0x%08X..0x%08X)\n", kReserve, kReserve + kReserveSize);
        return v;
    }();
    return on;
}

}  // namespace native::modern_memory

NFS_NATIVE(game::GetPS2HeapSize_hook, "GetPS2HeapSize", native::modern_memory::get_ps2_heap_size);
NFS_NATIVE(game::RaceParameters_InitWithDefaults_hook, "RaceParameters::InitWithDefaults", native::modern_memory::init_with_defaults);
NFS_NATIVE(game::bNewSlotPool_hook, "bNewSlotPool", native::modern_memory::new_slot_pool);
NFS_NATIVE(game::CalculateRacerPositions_hook, "CalculateRacerPositions", native::modern_memory::calculate_racer_positions);
NFS_NATIVE(game::Car_ctor_hook, "Car::Car", native::modern_memory::car_ctor);
NFS_NATIVE(game::FlailerTextChunk_SetString_hook, "FlailerTextChunk::SetString", native::modern_memory::set_string);
NFS_NATIVE(game::tCopManager_CreateCop_hook, "tCopManager::CreateCop", native::modern_memory::create_cop);
NFS_NATIVE(game::AICarController_Think_hook, "AICarController::Think", native::modern_memory::ai_think);
