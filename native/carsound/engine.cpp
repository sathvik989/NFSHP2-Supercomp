// The port's own player car engine sound (engine.hpp).

#include "engine.hpp"

#include "bank.hpp"
#include "mixer.hpp"

#include "game/game.hpp"
#include "modern_mode.hpp"
#include "players.hpp"
#include "sound4.hpp"

#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace native::carsound {

namespace {

// the release's Car (State at +0x40) and CarTypeInfo (Sound at +0x330) fields read here
constexpr std::uint32_t kCarInfo = 0xCu, kCarGear = 0x3C8u, kCarThrottle = 0x3CCu, kCarRPM = 0x3D0u, kCarPosition = 0x60u;  // (State.Position, +0x20)
constexpr std::uint32_t kInfoMaxRPM = 0x2B8u;  // Engine.MaxRPM
constexpr std::uint32_t kSoundBaseName = 0x330u, kSoundPrefix = 0x356u, kSoundIdleOffset = 0x35Eu, kSoundTimbre = 0x360u,
                        kSoundBendRange = 0x364u, kSoundBaseAdd = 0x366u, kSoundDetune = 0x368u, kSoundVolume = 0x380u;
constexpr std::uint32_t kPlayerCar = 4u, kPlayerPOV = game::Player_PlayerSettings;  // cPlayerSettings +0: DriveCameraPOVIndex

// the game's CrossFade[128 + 1] (an equal-power curve over 0..127)
constexpr std::uint8_t kCrossFade[129] = {
    0,   3,   7,   10,  13,  16,  19,  22,  24,  27,  29,  31,  33,  35,  37,  39,  41,  43,  45,  46,  48,  50,  51,  53,  54,  55,
    57,  58,  60,  61,  62,  63,  65,  66,  67,  68,  69,  70,  71,  72,  73,  74,  75,  76,  77,  78,  79,  80,  81,  82,  83,  84,
    84,  85,  86,  87,  88,  88,  89,  90,  91,  91,  92,  93,  94,  94,  95,  96,  96,  97,  98,  98,  99,  100, 100, 101, 101, 102,
    103, 103, 104, 104, 105, 106, 106, 107, 107, 108, 108, 109, 109, 110, 110, 111, 111, 112, 112, 113, 113, 114, 114, 115, 115, 116,
    116, 117, 117, 118, 118, 119, 119, 119, 120, 120, 121, 121, 122, 122, 122, 123, 123, 124, 124, 125, 125, 125, 126, 127, 127};

// the rest of the game's chain after the voice (the SFX category volume, the SPU2 cores' master volumes): measured, not yet
// read (2026-11-18, 4 players, full throttle, reports/..._f003874: the game's two player engines ~2600 rms each, ours ~6500
// at 1.0)
constexpr float kGameLevel = 0.4f;

// BasePlayerCarSound::SoundEnvelope: full volume (1.3, capped at 1) at the source, nothing past 260 m
constexpr float kEnvelopeMax = 1.3f, kEnvelopeCutOff = 260.0f;

float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }
std::string ldstr(std::uint32_t a, std::uint32_t max) {
    std::string s;
    for (std::uint32_t i = 0; i < max; ++i) {
        const char c = static_cast<char>(ps2::ld8(a + i));
        if (!c) break;
        s += c;
    }
    return s;
}

// one car's engine, as PlayerEngineSound keeps it
struct Engine {
    std::uint32_t car = 0;
    int throttle = 0;          // CurrThrottle, 0..255
    float rpm = 0;             // CurrentRPM
    int gear = -1;
    float shift = 1;           // GearShiftVolumeScale
    float voice[kEngineSamples] = {};  // each voice's volume (0..127), eased as the sound driver's
};
Engine g_engines[native::players::kMaxPlayers];
std::uint32_t g_last_world = 0;
std::uint32_t g_ours[native::players::kMaxPlayers] = {};  // the cars our engine plays this frame (AIEngineSound silent)

bool enabled() {
    static const bool on = [] { const char *v = std::getenv("NFS_CARSOUND"); return !v || *v != '0'; }();
    return on;
}

// smooth<float>(current, target, up, down)
float smooth(float c, float t, float up, float down) {
    if (t > c + up) return c + up;
    if (t < c - down) return c - down;
    return t;
}

// one game step of the engine (UpdateEngineSound: RampThrottle, the rpm, UpdateGearShiftEffect)
void step(Engine &e, std::uint32_t info) {
    const int target = static_cast<int>(std::clamp(ldf(e.car + kCarThrottle), 0.0f, 1.0f) * 255.0f);
    if (target > e.throttle) {
        e.throttle += (target - e.throttle) / 2;
        if (e.throttle >= 0xFE) e.throttle = 255;
    } else {
        e.throttle += (target - e.throttle) / 8;
        if (e.throttle < 9) e.throttle = 0;
    }
    // (the game's UpdateToRedLineRPM rescales the rpm to the gearbox's red line in physics mode: not yet here)
    const float rpm = ldf(e.car + kCarRPM) - static_cast<float>(ps2::ld16(info + kSoundIdleOffset));
    e.rpm = smooth(e.rpm, rpm, 270.0f, 650.0f);
    // gear shift: the engine dips while the gearbox shifts up (above 1500 rpm), back at 0.2 a step
    const int gear = static_cast<int>(ps2::ld32(e.car + kCarGear));
    if (e.gear >= 0 && gear > e.gear && ldf(e.car + kCarRPM) > 1500.0f) e.shift = 0.4f;
    else e.shift += (1.0f - e.shift) * 0.2f;
    e.gear = gear;
}

// its voices this frame (UpdateEngine): sources for the mixer
// the sound driver's pan of an azimuth (GetPanFromAzimuth), -127 .. 127
int pan_of(std::uint16_t azimuth) {
    if (azimuth < 0x4001u) return static_cast<int>(azimuth) * 127 >> 14;
    if (azimuth < 0xC000u) return azimuth < 0x8000u ? static_cast<int>(0x8000u - azimuth) * 127 >> 14 : -(static_cast<int>(azimuth - 0x8000u) * 127 >> 14);
    return -(static_cast<int>(0x10000u - azimuth) * 127 >> 14);
}

void voices(Engine &e, int player, std::uint16_t azimuth, std::uint32_t info, const Bank &bank, const Curves &curves,
            float listener[3], std::vector<mixer::Source> &out) {
    const float px = ldf(e.car + kCarPosition), py = ldf(e.car + kCarPosition + 4), pz = ldf(e.car + kCarPosition + 8);
    // the distance volume from its player's camera (Sound3d::Update with the player envelope), x the camera's engine volume
    const float dx = px - listener[0], dy = py - listener[1], dz = pz - listener[2];
    const float d = std::sqrt(dx * dx + dy * dy + dz * dz), k = d / kEnvelopeCutOff;
    const float dist = d > kEnvelopeCutOff ? 0.0f : std::min(1.0f, kEnvelopeMax * (1.0f - std::sqrt(std::max(0.0f, 2.0f * k - k * k))));
    const std::uint32_t p = ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(player));
    const int pov = std::clamp(static_cast<int>(static_cast<std::int8_t>(ps2::ld8(p + kPlayerPOV))), 0, 3);
    const float pov_volume = ldf(game::POVVolumeTable + 12u * static_cast<std::uint32_t>(pov));
    const int volume = static_cast<int>(dist * pov_volume * 127.0f);
    const float max_rpm = ldf(info + kInfoMaxRPM);
    const int level = std::clamp(max_rpm > 0 ? static_cast<int>(e.rpm / max_rpm * 440.0f) : 0, 0, kLevels - 1);
    int ratio = std::min(127, e.throttle + (e.throttle >> 5));
    if (ratio < 4) ratio = 0;
    const int timbre = std::min<int>(127, static_cast<std::int8_t>(ps2::ld8(info + kSoundTimbre + static_cast<std::uint32_t>(pov))));
    const int bend = static_cast<std::int16_t>(ps2::ld16(info + kSoundBendRange)), add = static_cast<std::int16_t>(ps2::ld16(info + kSoundBaseAdd));
    const int bent = ((static_cast<int>(static_cast<std::int8_t>(static_cast<int>(static_cast<float>(level * 127) * (1.0f / 440.0f)))) - 64) * bend) >> 6;
    for (int t = 0; t < 2; ++t)  // [0] coast, [1] load
        for (int i = 0; i < 8; ++i) {
            const int k = curves.patch[t][i];
            if (k < 0 || k >= kEngineSamples || !bank.engine[k].ok()) continue;
            int v = ((curves.volume[t][i][level] * volume) >> 7) * kCrossFade[t == 0 ? 127 - ratio : ratio] >> 7;
            if (v != 0) {
                v = std::min(127, (v * 5) >> 2);
                const bool exhaust = k == 3 || k == 4 || k == 5 || k == 9 || k == 10 || k == 11;  // the bank's *x* samples
                const float scale = e.shift * ldf(info + kSoundVolume + 4u * static_cast<std::uint32_t>(k));
                v = static_cast<int>(static_cast<float>((v * kCrossFade[exhaust ? timbre : 127 - timbre]) >> 7) * scale);
            }
            // the sound driver eases a voice's volume to its target, 15 a step
            float &cur = e.voice[k];
            cur = cur < static_cast<float>(v) ? std::min(static_cast<float>(v), cur + 15.0f) : std::max(static_cast<float>(v), cur - 15.0f);
            if (cur <= 0.0f) continue;
            const int detune = static_cast<std::int16_t>(ps2::ld16(info + kSoundDetune + 2u * static_cast<std::uint32_t>(k)));
            const float octaves = static_cast<float>(add + detune + bent) * (1.0f / 1200.0f);
            // the voice as the sound driver sets it: volume / 127 x the patch's volume, panned by the azimuth
            // (GetVolumesFromPan); azimuth 0 (one player on the whole width): a stereo pair at +-Seperation 8000
            mixer::Source s;
            s.id = 0x100u * static_cast<std::uint32_t>(player + 1) + static_cast<std::uint32_t>(k);
            s.sound = bank.engine[k].sound();
            s.rate = bank.engine[k].rate * std::exp2(std::clamp(octaves, -2.0f, 2.0f));
            s.gain = cur / 127.0f * bank.engine[k].volume * kGameLevel;
            s.position[0] = px, s.position[1] = py, s.position[2] = pz;
            s.owner = player;
            if (azimuth != 0) {
                s.pan = static_cast<float>(pan_of(azimuth)) / 127.0f;
                out.push_back(s);
            } else {
                s.pan = static_cast<float>(pan_of(8000)) / 127.0f;
                out.push_back(s);
                s.id += 0x40u, s.pan = -s.pan;
                out.push_back(s);
            }
        }
}

}  // namespace

bool replaces(unsigned car) {
    if (!car) return false;
    for (std::uint32_t c : g_ours)
        if (c == car) return true;
    return false;
}

void frame() {
    std::fill(std::begin(g_ours), std::end(g_ours), 0u);
    static std::vector<mixer::Source> sources;
    sources.clear();
    mixer::Listener listeners[mixer::kMaxListeners] = {};
    // every player's car while two or more players race (Modern mode): split screen as the game plays it
    const int slots = native::players::moved() ? native::players::kMaxPlayers : 2;
    int players = 0;
    for (int n = 0; n < slots; ++n) players += ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n)) ? 1 : 0;
    const std::uint32_t coordinator = ps2::ld32(game::pRaceCoordinator);
    const bool racing = enabled() && native::modern_mode::on() && players >= 2 && ps2::ld32(game::CurrentGameFlowState) == 6;
    const bool paused = coordinator && ps2::ld32(coordinator) == 6;
    const Curves *curves = racing ? engine_curves() : nullptr;
    if (curves) {
        static bool law = false;
        if (!law) {
            float table[256];
            for (std::uint32_t i = 0; i < 256; ++i) table[i] = static_cast<float>(ps2::ld16(game::bSnd_nArraydBPanTable + 2u * i)) / 16384.0f;
            mixer::set_pan_law(table), law = true;
        }
        const bool four = slots > 3 && ps2::ld32(native::players::by_number() + 12u) != 0;
        const std::uint32_t world = ps2::ld32(game::WorldTimeFrames);
        const bool stepped = world != g_last_world;
        g_last_world = world;
        const std::uint16_t side = ps2::ld16(game::CarSoundMultiPlayerAzimuth);
        for (int n = 0; n < slots; ++n) {
            const std::uint32_t player = ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n));
            const std::uint32_t car = player ? ps2::ld32(player + kPlayerCar) : 0, info = car ? ps2::ld32(car + kCarInfo) : 0;
            Engine &e = g_engines[n];
            if (!info) { e = Engine{}; continue; }
            const Bank *bank = engine_bank(ldstr(info + kSoundBaseName, kSoundPrefix - kSoundBaseName),
                                           ldstr(info + kSoundPrefix, kSoundIdleOffset - kSoundPrefix));
            if (!bank) continue;
            g_ours[n] = car;  // (silent in the game's sound from here on, also while paused)
            if (e.car != car) e = Engine{}, e.car = car;
            // its listener: its camera (Player::ViewID's view)
            mixer::Listener &l = listeners[n];
            l.on = true;
            l.position[0] = ldf(car + kCarPosition), l.position[1] = ldf(car + kCarPosition + 4), l.position[2] = ldf(car + kCarPosition + 8);
            if (const std::uint32_t cam = native::sound4::player_camera(n))
                for (int i = 0; i < 3; ++i) l.position[i] = ldf(cam + 0x40u + 4u * static_cast<std::uint32_t>(i));
            // its azimuth as BasePlayerCarSound gives it (PlayerAzimuth): the left column's players -CarSoundMultiPlayerAzimuth,
            // the right's +; player 3 of 3 (the whole width) 0, as a lone player's
            const std::uint16_t azimuth = (n == 2 && !four) ? 0 : (n & 1) ? side : static_cast<std::uint16_t>(-side);
            if (paused) continue;
            if (stepped) step(e, info);
            voices(e, n, azimuth, info, *bank, *curves, l.position, sources);
        }
    }
    mixer::publish(sources, listeners);
}

}  // namespace native::carsound

namespace {

// AIEngineSound::Update(float volume, bAngle azimuth, float pitch): the game's runs at volume 0 for the cars ours plays
// (this +0x20: pCar)
bool ai_engine_update(ps2::Cpu &c) {
    if (!native::carsound::replaces(ps2::ld32(c.r[4].w[0] + 0x20u))) return false;
    const float zero = 0.0f;
    std::memcpy(&c.f[12], &zero, 4);
    return false;  // (the game's own code, silent)
}

}  // namespace

// PlayerEngineSound::Update(float distVol, bAngle azimuth, float carDoppler): the same for players 1 / 2's cars
bool player_engine_update(ps2::Cpu &c) { return ai_engine_update(c); }

NFS_NATIVE(game::AIEngineSound_Update_hook, "AIEngineSound::Update", ai_engine_update);
NFS_NATIVE(game::PlayerEngineSound_Update_hook, "PlayerEngineSound::Update", player_engine_update);
