// The gameplay oracle (NATIVE_PORT.md): proof that the game plays exactly the same while what runs underneath changes
// (render code ported with PC floats, the emulated machine sped up, work moved between threads). Every game frame it
// hashes what gameplay is made of: each car's Car::State (position, orientation, velocities, driving state: 0x410
// bytes at +0x40) for the cars in World::CarTable, the world's random seed and its car position table. Frames are
// race frames: counted from the first frame the race coordinator is in RCSTATE_RACE_IN_PROGRESS, so a different
// loading time does not shift them.
//
//   NFS_GAMEPLAY_LOG=<file>     writes "frame hash" for every race frame
//   NFS_GAMEPLAY_CHECK=<file>   compares with such a file; reports the first frame that differs and a summary
//   NFS_GAMEPLAY_HOLD=<button>  the race's input for oracle runs: scripted presses still to come when the race is
//                               set up are dropped, the fly-by is skipped 50 frames in, and the button is held from
//                               race frame 0: the same input relative to the race in every run, whatever the loading took
//   NFS_GAMEPLAY_R2=<0..255>  R2's pressure from race frame 0 (with NFS_GAMEPLAY_HOLD=r2: a part-pressed trigger)
//   NFS_GAMEPLAY_PRESSES="<race frame>:<button>[:<frames>] ..."  more presses from race frame 0 (with NFS_GAMEPLAY_HOLD)
//   NFS_GAMEPLAY_SEED=<hex>     the boot random seed (below)
//   NFS_MEM_DUMP_AT=<race frames>  (H11, finding what differs between two runs) at those race frames (a list of
//                               numbers and ranges: 100-164,200), the whole of EE memory into NFS_MEM_DUMP_DIR
//                               (default memdump/): race_NNNNNN.ram (32 MB RAM, then the 16 KB scratchpad) and
//                               race_NNNNNN.json (frames, SP, the frame memory buffers); scripts/mem_diff.py compares
//                               two runs' dumps. Taken at eDisplayFrame's entry: the tick's simulation done, its
//                               rendering not yet started.
//   NFS_GAMEPLAY_DUMP_AT=<race frames>  with NFS_GAMEPLAY_DUMP=<prefix>: the hashed bytes at those race frames into
//                               <prefix>_NNNNNN.bin (scripts/gameplay_dump_diff.py names the fields that differ)
//   NFS_FRAME_STATE_LOG=<file>  per race frame one line of the state that moves with time rather than with the
//                               simulation (vblank counters, the pad ring, real / world time, seeds, loading and
//                               sound progress): two runs' logs side by side show which one parts first
//   NFS_MEM_HASH=<file>         the cheap first step: every race frame, a 64-bit hash of each 4 KB page of RAM and the
//                               scratchpad (64 KB per frame); scripts/mem_diff.py --hashes finds the first frame and
//                               the pages where two runs differ, then NFS_MEM_DUMP_AT dumps just those frames.
//
// Called from the eDisplayFrame hook (render_hooks.cpp), once per game frame.

#include "port/gameplay_oracle.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_memory.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/os.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace native::port {

namespace {

constexpr std::uint32_t kCurrentWorld = game::pCurrentWorld;  // World *pCurrentWorld
constexpr std::uint32_t kWorldNumCars = 0x1C, kWorldCarTable = 0x2C, kWorldCarPositions = 0x70, kWorldSeed = 0x178;
constexpr std::uint32_t kCarState = 0x40, kCarStateSize = 0x410;
constexpr std::uint32_t kRaceCoordinator = game::pRaceCoordinator;  // RaceCoordinator *pRaceCoordinator; +0 CurrentRCState
constexpr std::uint32_t kRaceInProgress = 3;              // RCSTATE_RACE_IN_PROGRESS

// where World's cars are: Modern's raised limits moved both tables (D12: LAN's hashes read the old places there, so no car was compared)
std::uint32_t car_table() { return native::modern_memory::limits_on() ? 0x1730u : kWorldCarTable; }
std::uint32_t car_places() { return native::modern_memory::limits_on() ? 0x1830u : kWorldCarPositions; }

std::uint64_t mix(std::uint64_t h, std::uint32_t v) { return (h ^ v) * 1099511628211ull; }

std::uint64_t hash_words(std::uint64_t h, std::uint32_t at, std::uint32_t bytes) {
    for (std::uint32_t i = 0; i < bytes; i += 4) h = mix(h, guest::rd<std::uint32_t>(at + i));
    return h;
}

// bVector3 fields: x, y, z (the fourth word is alignment padding, where the VU0 leaves whatever its last result was)
std::uint64_t hash_vec3s(std::uint64_t h, std::uint32_t at, std::uint32_t count) {
    for (std::uint32_t i = 0; i < count; ++i) h = hash_words(h, at + i * 16u, 12u);
    return h;
}

// Car::State with the padding of its bVector3 fields left out: GeometryPosition, Position, Velocity, Acceleration
// (+0x10..+0x50) and AngularVelocity, AngularAcceleration (+0x90..+0xB0) are bVector3; the rest is hashed whole,
// except RedLineSyncRPM (+0x394): the player's engine sound writes it (PlayerEngineSound::UpdateToRedLineRPM, from
// sound::Update) and nothing reads it (H11), and sound::Update only does its work when more than 8 ms of emulated
// ticks passed since it last did, so the value moves with what the code costs (the DetermineVisibleStrips skip changed
// it for one frame), not with gameplay.
constexpr std::uint32_t kRedLineSyncRpm = 0x394;
// address: pTopologyCoordinate (+4) too. LAN leaves it out (D12, the lead 2026-12-28): a Korean / Asian disc has two files fewer than the US
// one and some cars can lie 32 bytes further on in memory: games that agree would be called different. The oracle's references have it.
std::uint64_t hash_car_state(std::uint64_t h, std::uint32_t state, bool address = true) {
    h = hash_words(h, state, 4);
    if (address) h = hash_words(h, state + 4, 4);
    h = hash_words(h, state + 8, 8);
    h = hash_vec3s(h, state + 0x10, 4);
    h = hash_words(h, state + 0x50, 0x40);
    h = hash_vec3s(h, state + 0x90, 2);
    h = hash_words(h, state + 0xB0, kRedLineSyncRpm - 0xB0);
    return hash_words(h, state + kRedLineSyncRpm + 4, 0x410 - kRedLineSyncRpm - 4);
}

struct Oracle {
    std::FILE *log = nullptr, *check = nullptr;
    std::uint32_t world = 0;
    bool started = false;  // the race of this world began (race frame 0 was here)
    bool entered = false;  // its race coordinator left RCSTATE_NONE
    unsigned long flyby = 0;  // frames of the fly-by so far
    unsigned long frame = 0, compared = 0, differing = 0, first_bad = 0;
    bool ended = false;

    Oracle() {
        if (const char *p = std::getenv("NFS_GAMEPLAY_LOG")) log = std::fopen(p, "w");
        if (const char *p = std::getenv("NFS_GAMEPLAY_CHECK")) check = std::fopen(p, "r");
    }
    ~Oracle() { summary(); }
    void summary() {
        if (!check || ended) return;
        ended = true;
        if (differing) std::fprintf(stderr, "[gameplay] DIFFERENT: %lu of %lu frames compared differ, the first at race frame %lu\n", differing, compared, first_bad);
        else std::fprintf(stderr, "[gameplay] same: %lu race frames compared, all equal\n", compared);
    }
};

Oracle &oracle() {
    static Oracle o;
    return o;
}

using Ranges = std::vector<std::pair<unsigned long, unsigned long>>;

// a list of race frames and ranges (100-164,200)
Ranges parse_ranges(const char *spec) {
    Ranges out;
    for (const char *p = spec; p && *p;) {
        char *end = nullptr;
        const unsigned long a = std::strtoul(p, &end, 10);
        if (end == p) break;
        unsigned long b = a;
        if (*end == '-') b = std::strtoul(end + 1, &end, 10);
        out.emplace_back(a, b);
        if (*end != ',') break;
        p = end + 1;
    }
    return out;
}

bool in_ranges(const Ranges &r, unsigned long frame) {
    for (const auto &[a, b] : r)
        if (frame >= a && frame <= b) return true;
    return false;
}

const Ranges &gameplay_dump_frames() {
    static const Ranges frames = parse_ranges(std::getenv("NFS_GAMEPLAY_DUMP_AT"));
    return frames;
}

// NFS_FRAME_STATE_LOG: one line per race frame
void log_frame_state(unsigned long race_frame, std::uint32_t world) {
    static std::FILE *const out = [] {
        const char *p = std::getenv("NFS_FRAME_STATE_LOG");
        std::FILE *f = p && *p ? std::fopen(p, "w") : nullptr;
        if (f)
            std::fprintf(f, "# race_frame emu_frame FrameCounter eVBlankCounter ring_top ring_bottom ring_prepared RealTimeFrames "
                            "RealTimeElapsedQuantized RealLoopCounter WorldTimeFrames WorldLoopCounter bDefaultSeed world_seed "
                            "async_reads EntireDirectoryLoaded SOUND_IOP_REQUEST_LOAD sound_region_loading resource_files sound_updated\n");
        return f;
    }();
    if (!out) return;
    auto rd = [](std::uint32_t a) { return guest::rd<std::uint32_t>(a); };
    auto list_length = [&](std::uint32_t head) {  // a bList (HeadNode.Next at +0), bounded
        std::uint32_t n = 0;
        for (std::uint32_t p = rd(head); p && p != head && n < 100000; p = rd(p)) ++n;
        return n;
    };
    // sound::Update does its work only when more than 8 ms of ticks passed since it last did (nOldTick_4725, 0x00327F94):
    // 1 when it ran since the previous race frame
    static std::uint32_t last_sound_tick = 0;
    const std::uint32_t sound_tick = rd(game::sound_Update_nOldTick);
    const int sound_updated = sound_tick != last_sound_tick;
    last_sound_tick = sound_tick;
    std::fprintf(out, "%lu %llu %d %d %d %d %d %d %08X %d %d %d %08X %08X %u %d %d %d %u %d\n", race_frame,
                 static_cast<unsigned long long>(ps2::frame_count()), rd(game::FrameCounter), rd(game::eVBlankCounter), rd(game::JoystickRingBufferTop), rd(game::JoystickRingBufferBottom),
                 rd(game::JoystickRingBufferPreparedTop), rd(game::RealTimeFrames), rd(game::RealTimeElapsedQuantized), rd(game::RealLoopCounter), rd(game::WorldTimeFrames), rd(game::WorldLoopCounter), rd(game::bDefaultSeed),
                 world ? rd(world + kWorldSeed) : 0, list_length(game::AsyncEntryList), rd(game::EntireDirectoryLoaded), rd(game::SOUND_IOP_REQUEST_LOAD),
                 guest::rd<std::uint8_t>(game::bSoundRegionLoadingInProgress), list_length(game::ResourceFileList), sound_updated);
    std::fflush(out);
}

// NFS_MEM_DUMP_AT (race frames) / NFS_MEM_DUMP_FRAMES (emulated frames): the frames to dump, as [first, last] ranges
std::vector<std::pair<unsigned long, unsigned long>> parse_frames(const char *name) {
    std::vector<std::pair<unsigned long, unsigned long>> out;
    const char *spec = std::getenv(name);
    for (const char *p = spec; p && *p;) {
        char *end = nullptr;
        const unsigned long a = std::strtoul(p, &end, 10);
        if (end == p) break;
        unsigned long b = a;
        if (*end == '-') b = std::strtoul(end + 1, &end, 10);
        out.emplace_back(a, b);
        p = *end == ',' ? end + 1 : end;
        if (*end != ',') break;
    }
    return out;
}

const std::vector<std::pair<unsigned long, unsigned long>> &dump_frames() {
    static const std::vector<std::pair<unsigned long, unsigned long>> frames = parse_frames("NFS_MEM_DUMP_AT");
    return frames;
}

// NFS_MEM_DUMP_FRAMES=<emulated frames> (H20b: a run that saved a state and a run that loaded it, compared at the same
// frames, race or not): files named by the emulated frame (race_<frame>.ram, so mem_diff.py pairs them)
const std::vector<std::pair<unsigned long, unsigned long>> &dump_emulated_frames() {
    static const std::vector<std::pair<unsigned long, unsigned long>> frames = parse_frames("NFS_MEM_DUMP_FRAMES");
    return frames;
}

// NFS_MEM_HASH: per race frame, "MHSH", race frame, emulated frame (u64), SP, the two frame memory buffers and their
// size, the page count, then one u64 per 4 KB page (RAM, then the scratchpad)
void hash_memory(unsigned long race_frame) {
    static std::FILE *const out = [] {
        const char *p = std::getenv("NFS_MEM_HASH");
        return p && *p ? std::fopen(p, "wb") : static_cast<std::FILE *>(nullptr);
    }();
    if (!out) return;
    const std::uint32_t kPage = 4096, kPages = (ps2::ram_size() + ps2::kScratchpadSize) / kPage;  // (H48a: the PS2's 32 MB in Original)
    constexpr std::uint32_t kFrameMemoryBufferSize = game::FrameMemoryBufferSize, kFrameMemoryBuffer = game::FrameMemoryBuffer;
    static std::vector<std::uint64_t> hashes(kPages);
    for (std::uint32_t page = 0; page < kPages; ++page) {
        const std::uint8_t *p = page < ps2::ram_size() / kPage ? ps2::g_ram + page * kPage : ps2::g_spr + (page - ps2::ram_size() / kPage) * kPage;
        std::uint64_t h = 1469598103934665603ull;
        for (std::uint32_t k = 0; k < kPage; k += 8) {
            std::uint64_t w;
            std::memcpy(&w, p + k, 8);
            h = (h ^ w) * 1099511628211ull;
            h ^= h >> 29;
        }
        hashes[page] = h;
    }
    const std::uint32_t head[8] = {0x4853484Du, static_cast<std::uint32_t>(race_frame), static_cast<std::uint32_t>(ps2::frame_count()),
                                   static_cast<std::uint32_t>(ps2::frame_count() >> 32), ps2::g_cpu.r[29].w[0],
                                   guest::rd<std::uint32_t>(kFrameMemoryBuffer), guest::rd<std::uint32_t>(kFrameMemoryBuffer + 4),
                                   guest::rd<std::uint32_t>(kFrameMemoryBufferSize)};
    std::fwrite(head, sizeof head, 1, out);
    std::fwrite(&kPages, 4, 1, out);
    std::fwrite(hashes.data(), 8, kPages, out);
    std::fflush(out);
}

void dump_memory(unsigned long race_frame, bool force = false) {
    bool wanted = force;
    for (const auto &[a, b] : dump_frames()) wanted = wanted || (race_frame >= a && race_frame <= b);
    if (!wanted) return;
    static const std::string dir = [] {
        const char *d = std::getenv("NFS_MEM_DUMP_DIR");
        std::string out = d && *d ? d : "memdump";
        mkdir(out.c_str(), 0755);
        return out;
    }();
    char name[64];
    std::snprintf(name, sizeof name, "/race_%06lu", race_frame);
    if (std::FILE *f = std::fopen((dir + name + ".ram").c_str(), "wb")) {
        std::fwrite(ps2::g_ram, 1, ps2::ram_size(), f);
        std::fwrite(ps2::g_spr, 1, ps2::kScratchpadSize, f);
        std::fclose(f);
    }
    constexpr std::uint32_t kFrameMemoryBufferSize = game::FrameMemoryBufferSize, kFrameMemoryBuffer = game::FrameMemoryBuffer, kCurrentBufferPos = game::CurrentBufferPos;
    if (std::FILE *f = std::fopen((dir + name + ".json").c_str(), "w")) {
        std::fprintf(f, "{\"race_frame\": %lu, \"frame\": %llu, \"sp\": %u, \"frame_memory\": [%u, %u], \"frame_memory_size\": %u, \"current_buffer_pos\": %u}\n",
                     race_frame, static_cast<unsigned long long>(ps2::frame_count()), ps2::g_cpu.r[29].w[0], guest::rd<std::uint32_t>(kFrameMemoryBuffer),
                     guest::rd<std::uint32_t>(kFrameMemoryBuffer + 4), guest::rd<std::uint32_t>(kFrameMemoryBufferSize), guest::rd<std::uint32_t>(kCurrentBufferPos));
        std::fclose(f);
    }
    std::fprintf(stderr, "[memdump] race frame %lu -> %s%s.ram\n", race_frame, dir.c_str(), name);
}

}

// LAN play (runtime lan_play.inc): what gameplay is made of, each game frame, for the session's "are the games the same" (the whole of memory is
// not: what a machine draws reaches render-side memory - the sun's Z window, NATIVE_RENDER_COUPLING.md 2026-12-18 - and each machine draws its own view)
// World::Random(int) / (float), at their entry - NFS_LAN_LOG=4: every draw from the world's random numbers with the caller's address, the world's step
// and the seed before it (two machines' logs side by side: the first draw only one of them makes is where their games part)
bool world_random_log(ps2::Cpu &c) {
    static const bool on = [] { const char *v = std::getenv("NFS_LAN_LOG"); return v && *v == '4'; }();
    // LAN play: the collision's own draws do not move the world's random numbers. VCWitness::VClip (release 0x001D2390; release-new code) leaves a
    // cycle of its search by starting again from two features picked with World::Random(int) (at 0x001D26E0 / 0x001D2704, up to 3 times a call: s7
    // counts them) - ~8 draws a game step in a race, one pair for every pair of bodies whose search cycles. Which pairs are tested is not the same
    // on two machines step by step (found 2026-12-21: one machine tested one more pair from some step on, with every car's state still equal), so
    // the world's seed parted and the AI with it. In a session the pick comes from the call itself (the restart's number, the draw's place, the
    // range): the same on every machine whatever else was tested, and the seed is left alone. Outside a session: the game's own, untouched.
    if (const std::uint32_t ra = c.r[31].w[0]; (ra == 0x001D26E8u || ra == 0x001D270Cu) && ps2::lan_player() >= 0) {
        const std::uint32_t range = c.r[5].w[0];
        std::uint64_t h = (static_cast<std::uint64_t>(c.r[23].w[0]) + 1u) * 0x9E3779B97F4A7C15ull + ra * 0xD1B54A32D192ED03ull + range;
        h ^= h >> 29, h *= 0xBF58476D1CE4E5B9ull, h ^= h >> 32;
        c.r[2].sd[0] = static_cast<std::int32_t>(range ? static_cast<std::uint32_t>(h % range) : 0u);
        return true;
    }
    if (on) std::fprintf(stderr, "[lan4] world %u draw from %08X seed %08X\n", guest::rd<std::uint32_t>(game::WorldLoopCounter), c.r[31].w[0], guest::rd<std::uint32_t>(c.r[4].w[0] + kWorldSeed));
    return false;
}

void lan_frame(ps2::Cpu &c) {
    if (ps2::lan_player() < 0) {
        // (no session: NFS_LAN_LOG=3 still says each game step's state - the test of two machines starting the same race from the menus)
        if (static const bool each = [] { const char *v = std::getenv("NFS_LAN_LOG"); return v && *v == '3'; }(); each) {
            const std::uint32_t world = guest::rd<std::uint32_t>(kCurrentWorld);
            if (!world) return;
            std::uint64_t h = 1469598103934665603ull;
            const std::uint32_t cars = std::min<std::uint32_t>(guest::rd<std::uint32_t>(world + kWorldNumCars), 14u);
            h = mix(h, cars), h = mix(h, guest::rd<std::uint32_t>(world + kWorldSeed));
            h = hash_vec3s(h, world + car_places(), cars);
            for (std::uint32_t i = 0; i < cars; ++i)
                if (const std::uint32_t car = guest::rd<std::uint32_t>(world + car_table() + i * 4u)) h = hash_car_state(h, car + kCarState, false);
            std::fprintf(stderr, "[lan3] world %u frames %u cars %u seed %08X state %016llX\n", guest::rd<std::uint32_t>(game::WorldLoopCounter), guest::rd<std::uint32_t>(game::WorldTimeFrames), cars,
                         guest::rd<std::uint32_t>(world + kWorldSeed), static_cast<unsigned long long>(h));
        }
        return;
    }
    // a paused player's car is frozen where it was (the lead 2026-12-21) by the game's own knob, as Car::DebugSetPosition places a car: movement mode
    // NO_MOVEMENT (Car::SetMovementMode, TheMovementMode +0x24: no mover, the car stays at its Car::State), the State's velocities at zero meanwhile.
    // At the resume the State as kept at the pause and the mode it had: the mover is made again from the State, the car goes on as it was going.
    // (a hit puts a player's car back into PHYSICS - CarController::SetToPhysicsMode: frozen again the next game frame)
    {
        static std::uint32_t kept[4][kCarStateSize / 4], kept_car[4] = {}, kept_mode[4] = {};
        const std::uint32_t coordinator = guest::rd<std::uint32_t>(kRaceCoordinator);
        const bool racing = guest::rd<std::uint32_t>(kCurrentWorld) && coordinator && guest::rd<std::uint32_t>(coordinator) == kRaceInProgress;
        ps2::lan_racing(racing);
        const auto set_mode = [&](std::uint32_t car, std::uint32_t mode) {
            const ps2::Cpu saved = c;
            {
                ps2::NoUnwind hold;
                c.r[4].sd[0] = static_cast<std::int32_t>(car), c.r[5].sd[0] = static_cast<std::int32_t>(mode);
                ps2::call(c, game::Car_SetMovementMode, 32);
            }
            c = saved;
        };
        for (int k = 0; k < 4; ++k) {
            const std::uint32_t player = racing && k < ps2::lan_players() ? guest::rd<std::uint32_t>(native::players::by_number() + 4u * static_cast<std::uint32_t>(k)) : 0u;
            const std::uint32_t car = player ? guest::rd<std::uint32_t>(player + 4u) : 0u;
            if (!car || (kept_car[k] && kept_car[k] != car)) kept_car[k] = 0;
            if (!car) continue;
            const std::uint32_t state = car + kCarState;
            if (ps2::lan_paused(k) || ps2::lan_lost(k)) {  // (a lost machine's car stops the same way: only the machines still here see it, at the frame each lost it - two machines: one)
                if (!kept_car[k]) {
                    kept_car[k] = car, kept_mode[k] = guest::rd<std::uint32_t>(car + 0x24u);
                    // the others pass through it (the lead 2026-12-21): the game's own count, CollisionBody::CollisionsDisabled (+0x11 of the car's
                    // CarCollisionBody, Car +0x34; DisableCollisions adds one, AreCollisionsEnabled wants 0: no contact tests are made with the body)
                    if (const std::uint32_t body = guest::rd<std::uint32_t>(car + 0x34u)) ps2::st8(body + 0x11u, static_cast<std::uint8_t>(ps2::ld8(body + 0x11u) + 1u));
                    for (std::uint32_t i = 0; i < kCarStateSize; i += 4) kept[k][i / 4] = guest::rd<std::uint32_t>(state + i);
                }
                if (guest::rd<std::uint32_t>(car + 0x24u) != 0u) {
                    set_mode(car, 0u);
                    for (std::uint32_t i = 0; i < kCarStateSize; i += 4) {
                        const bool moving = (i >= 0x30 && i < 0x50) || (i >= 0x90 && i < 0xB0);
                        ps2::st32(state + i, moving ? 0u : kept[k][i / 4]);
                    }
                }
            } else if (kept_car[k]) {
                for (std::uint32_t i = 0; i < kCarStateSize; i += 4) ps2::st32(state + i, kept[k][i / 4]);
                set_mode(car, kept_mode[k]);
                if (const std::uint32_t body = guest::rd<std::uint32_t>(car + 0x34u); body && ps2::ld8(body + 0x11u)) ps2::st8(body + 0x11u, static_cast<std::uint8_t>(ps2::ld8(body + 0x11u) - 1u));
                kept_car[k] = 0;
            }
        }
    }
    // NFS_LAN_LOG=1: every half second players 1 and 2's cars: how far apart, each one's speed (m/s), who is paused
    if (static const bool log = std::getenv("NFS_LAN_LOG") != nullptr; log && ps2::frame_count() % 30 == 0) {
        const std::uint32_t a = guest::rd<std::uint32_t>(native::players::by_number()), b = guest::rd<std::uint32_t>(native::players::by_number() + 4u);
        const std::uint32_t ca = a ? guest::rd<std::uint32_t>(a + 4u) : 0u, cb = b ? guest::rd<std::uint32_t>(b + 4u) : 0u;
        if (ca && cb) {
            const auto f = [](std::uint32_t at) { return static_cast<double>(guest::rd<float>(at)); };
            const double dx = f(ca + 0x60u) - f(cb + 0x60u), dy = f(ca + 0x64u) - f(cb + 0x64u);
            std::fprintf(stderr, "[lan] frame %llu: the cars %.1f m apart, speeds %.1f / %.1f, paused %d / %d\n", static_cast<unsigned long long>(ps2::frame_count()), std::sqrt(dx * dx + dy * dy),
                         std::hypot(f(ca + 0x70u), f(ca + 0x74u)), std::hypot(f(cb + 0x70u), f(cb + 0x74u)), ps2::lan_paused(0) ? 1 : 0, ps2::lan_paused(1) ? 1 : 0);
        }
    }
    // NFS_LAN_LOG=2: every game frame its field, the game's loop counters, the world's seed and player 1's car's place (which of them parts first when
    // two machines' games differ: a diff of the two logs)
    if (static const bool each = [] { const char *v = std::getenv("NFS_LAN_LOG"); return v && *v == '2'; }(); each) {
        const std::uint32_t world = guest::rd<std::uint32_t>(game::pCurrentWorld), a = guest::rd<std::uint32_t>(native::players::by_number());
        const std::uint32_t ca = a ? guest::rd<std::uint32_t>(a + 4u) : 0u;
        std::fprintf(stderr, "[lan2] %llu real %u world %u frames %u seed %08X car %08X %08X %08X t %llu\n", static_cast<unsigned long long>(ps2::frame_count()),
                     guest::rd<std::uint32_t>(game::RealLoopCounter), guest::rd<std::uint32_t>(game::WorldLoopCounter), guest::rd<std::uint32_t>(game::WorldTimeFrames),
                     world ? guest::rd<std::uint32_t>(world + kWorldSeed) : 0u, ca ? guest::rd<std::uint32_t>(ca + 0x60u) : 0u, ca ? guest::rd<std::uint32_t>(ca + 0x64u) : 0u,
                     ca ? guest::rd<std::uint32_t>(ca + 0x70u) : 0u, static_cast<unsigned long long>(ps2::now()));
    }
    // NFS_LAN_LOG=5: every game step each car's state (all the world's cars, not only the 14 compared), a short hash each: which car parts first
    if (static const bool each = [] { const char *v = std::getenv("NFS_LAN_LOG"); return v && *v == '5'; }(); each)
        if (const std::uint32_t world = guest::rd<std::uint32_t>(kCurrentWorld)) {
            const std::uint32_t cars = std::min<std::uint32_t>(guest::rd<std::uint32_t>(world + kWorldNumCars), 40u);
            std::string line;
            char one[24];
            for (std::uint32_t i = 0; i < cars; ++i) {
                const std::uint32_t car = guest::rd<std::uint32_t>(world + car_table() + i * 4u);
                const std::uint64_t ch = car ? hash_car_state(1469598103934665603ull, car + kCarState, false) : 0;
                std::snprintf(one, sizeof one, " %04X", static_cast<unsigned>((ch ^ (ch >> 16) ^ (ch >> 32) ^ (ch >> 48)) & 0xFFFFu));
                line += one;
            }
            std::fprintf(stderr, "[lan5] world %u cars %u seed %08X:%s\n", guest::rd<std::uint32_t>(game::WorldLoopCounter), guest::rd<std::uint32_t>(world + kWorldNumCars),
                         guest::rd<std::uint32_t>(world + kWorldSeed), line.c_str());
        }
    std::uint64_t h = 1469598103934665603ull;
    if (const std::uint32_t world = guest::rd<std::uint32_t>(kCurrentWorld)) {
        const std::uint32_t cars = std::min<std::uint32_t>(guest::rd<std::uint32_t>(world + kWorldNumCars), 14u);
        h = mix(h, cars);
        h = mix(h, guest::rd<std::uint32_t>(world + kWorldSeed));
        h = hash_vec3s(h, world + car_places(), cars);
        for (std::uint32_t i = 0; i < cars; ++i)
            if (const std::uint32_t car = guest::rd<std::uint32_t>(world + car_table() + i * 4u)) h = hash_car_state(h, car + kCarState, false);
    }
    ps2::lan_gameplay(h);
}

void gameplay_frame() {
    Oracle &o = oracle();
    static const bool hashing = std::getenv("NFS_MEM_HASH") != nullptr;
    static const bool state_log = std::getenv("NFS_FRAME_STATE_LOG") != nullptr;
    static const bool gameplay_dump = std::getenv("NFS_GAMEPLAY_DUMP") != nullptr;
    if (!dump_emulated_frames().empty()) {  // NFS_MEM_DUMP_FRAMES
        const unsigned long frame = static_cast<unsigned long>(ps2::frame_count());
        for (const auto &[a, b] : dump_emulated_frames())
            if (frame >= a && frame <= b) {
                dump_memory(frame, true);
                break;
            }
    }
    if (!o.log && !o.check && dump_frames().empty() && !hashing && !state_log && !gameplay_dump) return;
    const std::uint32_t world = guest::rd<std::uint32_t>(kCurrentWorld);
    const std::uint32_t coordinator = guest::rd<std::uint32_t>(kRaceCoordinator);
    const bool racing = world && coordinator && guest::rd<std::uint32_t>(coordinator) == kRaceInProgress;
    const std::uint32_t state = world && coordinator ? guest::rd<std::uint32_t>(coordinator) : 0;
    if (world != o.world) o.world = world, o.started = false, o.entered = false, o.flyby = 0;
    if (state >= 1 && state <= kRaceInProgress && !o.entered) {
        // the race is being set up (fly-by, pre-race, race): with NFS_GAMEPLAY_HOLD the race's input is only that, so
        // scripted presses (menu navigation, timed by video field) still to come are dropped, or a run that loads
        // sooner gets them in the race
        o.entered = true;
        if (std::getenv("NFS_GAMEPLAY_HOLD")) {
            auto &presses = ps2::g_options.presses;
            const std::uint64_t now = ps2::frame_count();
            presses.erase(std::remove_if(presses.begin(), presses.end(), [&](const ps2::Press &p) { return p.frame + p.frames > now; }), presses.end());
        }
    }
    // the fly-by before the race runs until a button: skipped 50 frames in, the same in every run
    if (state == 1 && o.entered && std::getenv("NFS_GAMEPLAY_HOLD") && o.flyby++ == 50) {
        ps2::Press press{};
        if (ps2::parse_press("0:cross", press)) {
            press.frame = ps2::frame_count() + 1;
            ps2::g_options.presses.push_back(press);
        }
    }
    if (racing && !o.started) {  // race frame 0
        o.started = true;
        o.frame = 0;
        static const char *hold = std::getenv("NFS_GAMEPLAY_HOLD");
        ps2::Press press{};
        if (hold && ps2::parse_press(std::string("0:") + hold, press)) {
            press.frame = ps2::frame_count() + 1, press.frames = 1000000;
            ps2::g_options.presses.push_back(press);
        }
        // NFS_GAMEPLAY_R2=<0..255>: R2's pressure (pad 1) from race frame 0, for a part-pressed trigger (trigger_controls.cpp)
        if (const char *r2 = std::getenv("NFS_GAMEPLAY_R2")) ps2::set_pad_pressure(9, static_cast<std::uint8_t>(std::atoi(r2)));
        if (const char *l2 = std::getenv("NFS_GAMEPLAY_L2")) ps2::set_pad_pressure(8, static_cast<std::uint8_t>(std::atoi(l2)));  // (L2's, with HOLD=l2)
        // NFS_GAMEPLAY_PRESSES="<race frame>:<button>[:<frames>] ...": more presses timed from race frame 0 (test runs:
        // e.g. the brake test of HANDLING_FUNCTIONS.md 16.1); input only, read once here
        if (const char *more = std::getenv("NFS_GAMEPLAY_PRESSES")) {
            std::string list = more;
            for (std::size_t a = 0, b; a < list.size(); a = b + 1) {
                b = list.find(' ', a);
                if (b == std::string::npos) b = list.size();
                ps2::Press p{};
                if (b > a && ps2::parse_press(list.substr(a, b - a), p)) {
                    p.frame += ps2::frame_count() + 1;
                    ps2::g_options.presses.push_back(p);
                }
            }
        }
    }
    if (!racing) return;
    // (Modern's raised limits move the world's tables: World +0x2C / +0x70 -> +0x1730 / +0x1830, modern_memory.cpp; read there, else Modern's dumps were of nothing)
    const std::uint32_t table = car_table(), places = car_places();
    // NFS_GAMEPLAY_DUMP=<file>: the hashed bytes at race frame 0, for finding what differs; with NFS_GAMEPLAY_DUMP_AT
    // at those race frames, into <file>_NNNNNN.bin (car count, world seed, then per car its address and Car::State,
    // then the car position table)
    static const char *dump = std::getenv("NFS_GAMEPLAY_DUMP");
    static const bool dump_at = std::getenv("NFS_GAMEPLAY_DUMP_AT") != nullptr;
    if (dump && dump_at && in_ranges(gameplay_dump_frames(), o.frame)) {
        char path[512];
        std::snprintf(path, sizeof path, "%s_%06lu.bin", dump, o.frame);
        if (std::FILE *f = std::fopen(path, "wb")) {
            const std::uint32_t n = std::min<std::uint32_t>(guest::rd<std::uint32_t>(world + kWorldNumCars), 14u);
            const std::uint32_t seed = guest::rd<std::uint32_t>(world + kWorldSeed);
            std::fwrite(&n, 4, 1, f);
            std::fwrite(&seed, 4, 1, f);
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::uint32_t car = guest::rd<std::uint32_t>(world + table + i * 4u);
                std::fwrite(&car, 4, 1, f);
                for (std::uint32_t k = 0; k < kCarStateSize; k += 4) {
                    const std::uint32_t w = car ? guest::rd<std::uint32_t>(car + kCarState + k) : 0;
                    std::fwrite(&w, 4, 1, f);
                }
            }
            for (std::uint32_t k = 0; k < n * 16u; k += 4) {
                const std::uint32_t w = guest::rd<std::uint32_t>(world + places + k);
                std::fwrite(&w, 4, 1, f);
            }
            std::fclose(f);
        }
    }
    if (o.frame == 0 && !dump_at) {
        if (std::FILE *f = dump ? std::fopen(dump, "wb") : nullptr) {
            const std::uint32_t n = std::min<std::uint32_t>(guest::rd<std::uint32_t>(world + kWorldNumCars), 14u);
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::uint32_t car = guest::rd<std::uint32_t>(world + table + i * 4u);
                for (std::uint32_t k = 0; car && k < kCarStateSize; k += 4) {
                    const std::uint32_t w = guest::rd<std::uint32_t>(car + kCarState + k);
                    std::fwrite(&w, 4, 1, f);
                }
            }
            std::fclose(f);
        }
    }
    const std::uint32_t cars = std::min<std::uint32_t>(guest::rd<std::uint32_t>(world + kWorldNumCars), 14u);
    std::uint64_t h = 1469598103934665603ull;
    h = mix(h, cars);
    h = mix(h, guest::rd<std::uint32_t>(world + kWorldSeed));
    h = hash_vec3s(h, world + places, cars);
    for (std::uint32_t i = 0; i < cars; ++i) {
        const std::uint32_t car = guest::rd<std::uint32_t>(world + table + i * 4u);
        if (car) h = hash_car_state(h, car + kCarState);
    }
    const unsigned long frame = o.frame++;
    if (!dump_frames().empty()) dump_memory(frame);
    if (hashing) hash_memory(frame);
    if (state_log) log_frame_state(frame, world);
    if (o.log) std::fprintf(o.log, "%lu %016llx\n", frame, static_cast<unsigned long long>(h));
    if (o.check) {
        unsigned long f = 0;
        unsigned long long want = 0;
        if (std::fscanf(o.check, "%lu %llx", &f, &want) != 2) {
            o.summary();
            return;
        }
        ++o.compared;
        if (f != frame || want != h) {
            if (!o.differing++) {
                o.first_bad = frame;
                std::fprintf(stderr, "[gameplay] DIFFERENT from race frame %lu on\n", frame);
            }
        }
    }
}

void gameplay_end() { oracle().summary(); }

namespace {

// SeedRandomNumber (0x0012EF80) seeds the game's random numbers from the timer at boot (bGetTicker() + 0x12345678), so
// two runs load into different races unless they load at the same moment. NFS_GAMEPLAY_SEED=<hex> (for oracle runs)
// stores that value into bDefaultSeed instead; the game's own Joylog recording and replay keep their way.
constexpr std::uint32_t kDefaultSeed = game::bDefaultSeed, kJoylogReplaying = game::Joylog_ReplayingFlag, kJoylogCapturing = game::Joylog_CapturingFlag;

bool seed_random_number(ps2::Cpu &) {
    static const char *forced = std::getenv("NFS_GAMEPLAY_SEED");
    if (!forced || guest::rd<std::int32_t>(kJoylogReplaying) || guest::rd<std::int32_t>(kJoylogCapturing)) return false;
    ps2::st32(kDefaultSeed, static_cast<std::uint32_t>(std::strtoul(forced, nullptr, 16)));
    return true;
}

}

}

NFS_NATIVE(game::SeedRandomNumber_hook, "SeedRandomNumber", native::port::seed_random_number);
NFS_NATIVE(game::World_Random_int_hook, "World::Random(int)", native::port::world_random_log);
NFS_NATIVE(game::World_Random_float_hook, "World::Random(float)", native::port::world_random_log);
