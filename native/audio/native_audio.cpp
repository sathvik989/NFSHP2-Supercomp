// Native in-game audio, step S2a (native_audio.hpp): the C++ side - the switches, the register tap, the bank map from the
// game's sound regions. The voices, the check and the files are in Rust (native/rust_assets src/audio.rs).
// S2b: the emitters of the chip's voices (each voice's sample -> the car whose sound object holds it), every player's listener,
// the port's own voices from its clients (carsound, car_voices.cpp) -> the engine (src/voices.rs).

#include "native_audio.hpp"
#include "audio_police.hpp"

#include "car_voices.hpp"
#include "carsound/bank.hpp"
#include "game/game.hpp"
#include "players.hpp"
#include "sound4.hpp"

#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <string>
#include <vector>

#if defined(NFS_RUST_ASSETS_BUILT)
extern "C" {
void nfs_audio_configure(bool verify, bool replace, const char *dump);
void nfs_audio_reg(std::uint32_t off, std::uint32_t value);
void nfs_audio_finish();
void nfs_audio_bank_begin();
void nfs_audio_bank_add(const char *name, std::uint32_t base_byte, const std::uint8_t *msb, std::size_t len, std::uint32_t count, const std::uint32_t *offsets,
                        const std::uint8_t *names);
void nfs_audio_bank_end();
void nfs_audio_emitters(const void *emitters);
void nfs_audio_sources(const native::audio::Voice *sources, std::uint32_t count, const void *listeners);
void nfs_audio_voices_configure(const std::uint16_t *pan_law, bool three_d);
void nfs_audio_voices_finish();
}
#endif

namespace native::audio_world {
void frame();  // (S4) audio_world.cpp: the jukebox's choice -> our music streamer
}

namespace native::audio {

namespace {

// bDriverPS2.c's tables (the release; beta in brackets): m_aRegion (SOUND_REGION_INFO *, 0x14 each: Name[16], StartPatch u16,
// EndPatch u16) 0x003320DC (0x003290D4), m_aPatch (SOUND_PATCH_INFO *, 0x34 each: Name[32] .. Offset u32 at +0x28 = the patch's
// SPU byte address once Patch_MSH_PatchInfo added the bank's) 0x003320E0 (0x003290D8), m_lNumRegionsLoaded u16 0x003320EE
// (0x003290E6)
constexpr std::uint32_t kRegionTable = 0x003320DCu, kPatchTable = 0x003320E0u, kNumRegions = 0x003320EEu;
constexpr std::uint32_t kRegionSize = 0x14u, kPatchSize = 0x34u, kMaxRegions = 50u, kMaxPatches = 256u;

// (S2b) the emitters: bVoiceMgr::Voices[48] (bVoice 8 bytes: m_VoiceId u16, m_pSample +4) 0x00327C88 (0x0031ED48); a Car's
// pBaseCarSound +0x854 (beta +0x850): BaseCarSound (Sound3d 0x20, pCar +0x20, HornSound +0x34 (HornSound3d 0xE0), SirenSound
// +0x38 (0x268), EngineSound +0x3C, TireSoundBlowOut +0x40 (a bSample 0xBC), TireSound[2] +0x44, pSoundEnvelope +0x4C);
// a player car's (BasePlayerCarSound 0x120, its envelope BasePlayerCarSound::SoundEnvelope 0x00310070 (0x003077E8): its
// engine PlayerEngineSound 0x1C08, tyres PlayerTireSound 0xAB8) or an AI's (BaseAICarSound 0x50: AIEngineSound 0x10C,
// kAITireSound 0x324); State.Position at Car +0x60
constexpr std::uint32_t kVoices = 0x00327C88u, kCarSound = 0x854u, kCarPosition = 0x60u, kPlayerEnvelope = 0x00310070u;
constexpr std::uint32_t kCameraPosition = 0x40u, kCameraDirection = 0x50u, kPlayerCar = 4u;

bool env_on(const char *name) {
    const char *v = std::getenv(name);
    return v && *v && *v != '0';
}

const bool g_on = [] {
#if defined(NFS_RUST_ASSETS_BUILT)
    if (!env_on("NFS_AUDIO_NATIVE")) return false;
    const char *v = std::getenv("PS2_RUST_MIXER");
    if (v && *v == '0') {
        std::fprintf(stderr, "[audio] NFS_AUDIO_NATIVE needs the Rust mixer (PS2_RUST_MIXER=0 set): off\n");
        return false;
    }
    const bool verify = env_on("NFS_AUDIO_VERIFY"), replace = env_on("NFS_AUDIO_REPLACE");
    nfs_audio_configure(verify, replace, std::getenv("NFS_AUDIO_DUMP"));
    ps2::set_audio_register_tap([](std::uint32_t off, std::uint32_t value) { nfs_audio_reg(off, value); });
    std::atexit(nfs_audio_finish);
    std::fprintf(stderr, "[audio] the native engine runs beside the chip (S2a)%s%s\n", verify ? "; check mode" : "", replace ? "; our voices replace the chip's copy" : "");
    return true;
#else
    return false;
#endif
}();

const bool g_rust_mixer = [] {
#if defined(NFS_RUST_ASSETS_BUILT)
    const char *v = std::getenv("PS2_RUST_MIXER");
    return !(v && *v == '0');
#else
    return false;
#endif
}();

std::vector<Voice> g_voices[kClients];

float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }

std::uint32_t rd32le(const std::vector<std::uint8_t> &d, std::size_t at) { std::uint32_t v; std::memcpy(&v, &d[at], 4); return v; }

// a region's two files, read once a name
struct Files {
    bool ok = false;
    std::vector<std::uint8_t> msb;
    std::vector<std::uint32_t> offsets;  // the MSH's patch offsets into the MSB
    std::vector<std::uint8_t> names;     // 32 bytes a patch
};

const Files &files(const std::string &region) {
    static std::map<std::string, std::unique_ptr<Files>> cache;
    auto &slot = cache[region];
    if (slot) return *slot;
    slot = std::make_unique<Files>();
    const auto msh = native::carsound::read_game_file("SOUND\\" + region + ".MSH"), msb = native::carsound::read_game_file("SOUND\\" + region + ".MSB");
    if (!msh || !msb || msh->size() < 12) {
        std::fprintf(stderr, "[audio] region %s: SOUND\\%s.MSH / .MSB not found on the disc\n", region.c_str(), region.c_str());
        return *slot;
    }
    const std::uint32_t count = rd32le(*msh, 8);
    for (std::uint32_t i = 0; i < count && 12 + kPatchSize * (i + 1) <= msh->size(); ++i) {
        const std::size_t o = 12 + kPatchSize * i;
        slot->offsets.push_back(rd32le(*msh, o + 0x28));
        slot->names.insert(slot->names.end(), msh->begin() + static_cast<std::ptrdiff_t>(o), msh->begin() + static_cast<std::ptrdiff_t>(o + 32));
    }
    slot->msb = std::move(*msb);
    slot->ok = true;
    return *slot;
}

std::string ldstr(std::uint32_t a, std::uint32_t max) {
    std::string s;
    for (std::uint32_t i = 0; i < max; ++i) {
        const char c = static_cast<char>(ps2::ld8(a + i));
        if (!c) break;
        s += c;
    }
    return s;
}

// S2a: the game's regions -> our bank map
void bank_map() {
#if defined(NFS_RUST_ASSETS_BUILT)
    const std::uint32_t regions = ps2::ld32(kRegionTable), patches = ps2::ld32(kPatchTable);
    const std::uint32_t n = ps2::ld16(kNumRegions);
    if (!regions || !patches || n > kMaxRegions) return;
    // what the game has loaded now: each region's name, patches and the SPU address of its first one
    struct Region {
        std::string name;
        std::uint32_t start, end, first;
        bool operator==(const Region &) const = default;
    };
    std::vector<Region> now;
    for (std::uint32_t r = 0; r < n; ++r) {
        const std::uint32_t at = regions + r * kRegionSize;
        Region g{ldstr(at, 16), ps2::ld16(at + 0x10), ps2::ld16(at + 0x12), 0};
        if (g.name.empty() || g.end < g.start || g.end >= kMaxPatches) continue;
        g.first = ps2::ld32(patches + g.start * kPatchSize + 0x28);
        now.push_back(g);
    }
    static std::vector<Region> last;
    if (now == last) return;
    last = now;
    // the banks that match the disc, and where: sent when that list changes (a region whose table does not match yet - a bank
    // loading into a slot gets its new addresses before its name - is looked at again the next frame)
    std::vector<std::pair<const Region *, std::uint32_t>> good;
    for (const Region &g : now) {
        const Files &f = files(g.name);
        if (!f.ok) continue;
        const std::uint32_t count = g.end - g.start + 1;
        // the disc's bank must be the one the game loaded: the same patches, each at the bank's base + its MSH offset
        bool same = f.offsets.size() == count;
        const std::uint32_t base = same ? g.first - f.offsets[0] : 0;
        std::string why = same ? "" : std::format("{} patches on the disc", f.offsets.size());
        for (std::uint32_t i = 0; same && i < count; ++i) {
            const std::uint32_t p = patches + (g.start + i) * kPatchSize;
            const std::string disc(reinterpret_cast<const char *>(&f.names[i * 32]), strnlen(reinterpret_cast<const char *>(&f.names[i * 32]), 32)), game = ldstr(p, 32);
            same = ps2::ld32(p + 0x28) - f.offsets[i] == base && game == disc;
            if (!same) why = std::format("patch {}: the game's {} at SPU 0x{:05X}, the disc's {} at +0x{:X} (bank at 0x{:05X})", i, game, ps2::ld32(p + 0x28), disc, f.offsets[i], base);
        }
        if (!same || (base & 1u)) {
            static std::map<std::string, std::string> said;  // (each case once)
            if (said[g.name] != why)
                said[g.name] = why, std::fprintf(stderr, "[audio] region %s (patches %u..%u): the disc's bank does not match the game's table (%s) - left to the chip\n", g.name.c_str(),
                                                 g.start, g.end, why.c_str());
            last.clear();
            continue;
        }
        good.emplace_back(&g, base);
    }
    static std::vector<std::pair<std::string, std::uint32_t>> sent;
    std::vector<std::pair<std::string, std::uint32_t>> list;
    for (const auto &[g, base] : good) list.emplace_back(g->name, base);
    if (list == sent) return;
    sent = list;
    nfs_audio_bank_begin();
    for (const auto &[g, base] : good) {
        const Files &f = files(g->name);
        const std::uint32_t count = g->end - g->start + 1;
        nfs_audio_bank_add(g->name.c_str(), base, f.msb.data(), f.msb.size(), count, f.offsets.data(), f.names.data());
        static std::map<std::string, std::uint32_t> said;  // (each bank once a place)
        if (auto it = said.find(g->name); it == said.end() || it->second != base)
            said[g->name] = base, std::fprintf(stderr, "[audio] bank %s: %u patches, %zu bytes at SPU 0x%05X..0x%05X (bytes)\n", g->name.c_str(), count, f.msb.size(), base,
                                              base + static_cast<std::uint32_t>(f.msb.size()));
    }
    nfs_audio_bank_end();
#endif
}

#if defined(NFS_RUST_ASSETS_BUILT)
// voices.rs NativeListener: on, position, forward, side
struct Listener {
    std::uint32_t on = 0;
    float position[3] = {}, forward[3] = {};
    float side = 0;
};
static_assert(sizeof(Listener) == 32);

struct Emitter {
    std::uint32_t has = 0;
    std::int32_t owner = -1;
    float position[3] = {};
};
static_assert(sizeof(Emitter) == 20);

// the sound driver's pan of an azimuth (GetPanFromAzimuth), -127 .. 127
int pan_of(std::uint16_t azimuth) {
    if (azimuth < 0x4001u) return static_cast<int>(azimuth) * 127 >> 14;
    if (azimuth < 0xC000u) return azimuth < 0x8000u ? static_cast<int>(0x8000u - azimuth) * 127 >> 14 : -(static_cast<int>(azimuth - 0x8000u) * 127 >> 14);
    return -(static_cast<int>(0x10000u - azimuth) * 127 >> 14);
}

// each chip voice's emitter, from the shared table (voice_emitters; the helicopter's rotor left to the game's pan here)
void emitters() {
    VoiceEmitter all[48];
    voice_emitters(all);  // (all empty when no race: sent so, as before)
    Emitter out[48] = {};
    for (std::uint32_t v = 0; v < 48; ++v)
        if (all[v].has && !all[v].chopper) {
            out[v].has = 1, out[v].owner = all[v].owner;
            for (int i = 0; i < 3; ++i) out[v].position[i] = all[v].position[i];
        }
    nfs_audio_emitters(out);
}

// every player's listener: its camera (Player::ViewID's view), the side of the screen its sounds take (the game's
// PlayerAzimuth / sound4.cpp: the left column -CarSoundMultiPlayerAzimuth, the right +, player 3 of 3 the whole width)
void listeners(Listener (&out)[native::players::kMaxPlayers], bool racing) {
    if (!racing) return;
    const int slots = native::players::moved() ? native::players::kMaxPlayers : 2;
    int players = 0;
    for (int n = 0; n < slots; ++n) players += ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n)) ? 1 : 0;
    const bool four = slots > 3 && ps2::ld32(native::players::by_number() + 12u) != 0;
    const float side = static_cast<float>(pan_of(ps2::ld16(game::CarSoundMultiPlayerAzimuth))) / 127.0f;
    for (int n = 0; n < slots; ++n) {
        const std::uint32_t cam = native::sound4::player_camera(n);
        if (!cam || !ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n))) continue;
        Listener &l = out[n];
        l.on = 1;
        for (int i = 0; i < 3; ++i)
            l.position[i] = ldf(cam + kCameraPosition + 4u * static_cast<std::uint32_t>(i)), l.forward[i] = ldf(cam + kCameraDirection + 4u * static_cast<std::uint32_t>(i));
        l.side = players < 2 || (n == 2 && !four) ? 0.0f : (n & 1) ? side : -side;
    }
}
#endif

// the race's cars (World::CarList: pCurrentWorld's first member, a bTList<Car>, Car +0 next, the list's head the World)
std::vector<std::uint32_t> race_cars() {
    std::vector<std::uint32_t> cars;
    if (!ps2::ld32(game::InGameFlag)) return cars;
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (!world) return cars;
    std::uint32_t node = ps2::ld32(world);
    for (int k = 0; node && node != world && k < 96; node = ps2::ld32(node), ++k) cars.push_back(node);
    return cars;
}

}  // namespace

// each chip voice's emitter: the car whose sound objects hold the voice's bSample (its place, its player); the helicopter:
// World +0x18 Helicopter -> Chopper (pChopperSound +0x0 -> ChopperSound: pChopper +0x20 checked, pChopperSample +0x24;
// CurrentPos +0x340: release ChopperSound::Update 0x00214F30 passes Chopper + 832 to Sound3d::Update)
bool voice_emitters(VoiceEmitter (&out)[48]) {
    for (VoiceEmitter &e : out) e = VoiceEmitter{};
    const std::vector<std::uint32_t> cars = race_cars();
    if (cars.empty()) return false;
    struct Range { std::uint32_t from, to, car; std::int32_t owner; bool engine; };
    std::vector<Range> ranges;
    std::uint32_t players[native::players::kMaxPlayers] = {};
    const int slots = native::players::moved() ? native::players::kMaxPlayers : 2;
    for (int n = 0; n < slots; ++n)
        if (const std::uint32_t p = ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n))) players[n] = ps2::ld32(p + kPlayerCar);
    for (const std::uint32_t car : cars) {
        const std::uint32_t snd = ps2::ld32(car + kCarSound);
        if (!snd || ps2::ld32(snd + 0x20u) != car) continue;
        const bool player = ps2::ld32(snd + 0x4Cu) == kPlayerEnvelope;
        std::int32_t owner = -1;
        for (int n = 0; n < slots; ++n)
            if (players[n] == car) owner = n;
        auto add = [&](std::uint32_t at, std::uint32_t size, bool engine = false) { if (at) ranges.push_back({at, at + size, car, owner, engine}); };
        add(ps2::ld32(snd + 0x3Cu), player ? 0x1C08u : 0x10Cu, true);
        add(snd, player ? 0x120u : 0x50u);
        add(ps2::ld32(snd + 0x34u), 0xE0u);
        add(ps2::ld32(snd + 0x38u), 0x268u);
        add(ps2::ld32(snd + 0x40u), 0xBCu);
        add(ps2::ld32(snd + 0x44u), player ? 0xAB8u : 0x324u);
        add(ps2::ld32(snd + 0x48u), player ? 0xAB8u : 0x324u);
    }
    std::uint32_t chopper = 0, rotor = 0;
    if (const std::uint32_t world = ps2::ld32(game::pCurrentWorld))
        if (const std::uint32_t c = ps2::ld32(world + 0x18u))
            if (const std::uint32_t cs = ps2::ld32(c); cs && ps2::ld32(cs + 0x20u) == c) chopper = c, rotor = ps2::ld32(cs + 0x24u);
    for (std::uint32_t v = 0; v < 48; ++v) {
        const std::uint32_t id = ps2::ld16(kVoices + 8u * v), sample = ps2::ld32(kVoices + 8u * v + 4u);
        if (!sample || id >= 48) continue;
        VoiceEmitter &e = out[id];
        if (rotor && sample == rotor) {
            e.has = e.chopper = true;
            for (int i = 0; i < 3; ++i) e.position[i] = ldf(chopper + 0x340u + 4u * static_cast<std::uint32_t>(i));
            continue;
        }
        for (const Range &r : ranges)
            if (sample >= r.from && sample < r.to) {
                e.has = true, e.owner = r.owner, e.engine = r.engine;
                for (int i = 0; i < 3; ++i) e.position[i] = ldf(r.car + kCarPosition + 4u * static_cast<std::uint32_t>(i));
                break;
            }
    }
    return true;
}

bool on() { return g_on; }
bool rust_mixer() { return g_rust_mixer; }

void set_voices(Client client, const std::vector<Voice> &voices) { g_voices[client] = voices; }

void frame() {
#if defined(NFS_RUST_ASSETS_BUILT)
    if (g_on) bank_map();
    if (g_on) native::audio_world::frame();  // (S4) the jukebox's / the movie's choice -> our streamer
    if (g_on) police::frame();  // (S3) the sirens' model and our siren voices (audio_police.cpp)
    if (!g_rust_mixer) return;
    static const bool three_d = [] { const char *e = std::getenv("NFS_AUDIO_3D"); return e && *e && *e != '0'; }();
    static const bool configured = [] {
        nfs_audio_voices_configure(nullptr, three_d);
        std::atexit(nfs_audio_voices_finish);
        if (three_d) std::fprintf(stderr, "[audio] NFS_AUDIO_3D: the port's voices placed from the world positions%s\n", g_on ? " (and the cars' chip voices we play)" : "");
        return true;
    }();
    (void)configured;
    const bool racing = ps2::ld32(game::InGameFlag) && ps2::ld32(game::CurrentGameFlowState) == 6;
    if (racing) {
        static bool law = false;  // the game's pan law, once it is in memory
        if (!law) {
            std::uint16_t table[256];
            for (std::uint32_t i = 0; i < 256; ++i) table[i] = ps2::ld16(game::bSnd_nArraydBPanTable + 2u * i);
            if (table[0] == 0x3FFFu) nfs_audio_voices_configure(table, three_d), law = true;
        }
    }
    Listener ls[native::players::kMaxPlayers] = {};
    listeners(ls, racing);
    if (g_on && racing) emitters();
    native::audio::car_voices::frame(racing);
    static std::vector<Voice> all;
    all.clear();
    for (const auto &v : g_voices) all.insert(all.end(), v.begin(), v.end());
    static bool sent = false;  // (nothing to say until a client has had something, or the emitters need the listeners)
    if (all.empty() && !sent && !(three_d && g_on && racing)) return;
    sent = true;
    nfs_audio_sources(all.data(), static_cast<std::uint32_t>(all.size()), ls);
#endif
}

}  // namespace native::audio
