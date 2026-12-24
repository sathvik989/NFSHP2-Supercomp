// Players 3 / 4's tyres, skids, surfaces, landings and horn (car_voices.hpp): EA's PlayerTireSound (decomp/game/
// CarSoundTires.c, release 0x2135A0..0x214250: the same logic, the Car's fields 4 bytes later) made native, step for step,
// fed from the car's state read only; its voices go to the native engine (native_audio.hpp audio::Voice, src/voices.rs).
// The numbers are the beta's constants (0x325E28.. and TireNoisePitchScale), the release's code reads the same ones.

#include "car_voices.hpp"

#include "native_audio.hpp"

#include "carsound/bank.hpp"
#include "game/game.hpp"
#include "modern_mode.hpp"
#include "players.hpp"
#include "sound4.hpp"

#include "ps2/memory.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace native::audio::car_voices {

namespace {

// the release's Car: its CarState at +0x40 (Velocity +0x30, AngularVelocity +0x90, WheelAngularVelocity[4] +0x2B0,
// WheelTouchingGround char[4] +0x310, WheelTerrain[4] +0x314, CrossedWheelTerrain[4] +0x324, WheelSlip bVector2[4] +0x334,
// WheelTractionUsage[4] +0x354, VelocityMagnitude +0x384, Throttle +0x38C), Position +0x60, CarTypeInfo +0xC, NumBlownTires
// s8 +0x84D, pBaseCarSound +0x854 (its HornSound3d * +0x34: Activated, the game's IsHonking, at +0)
constexpr std::uint32_t kState = 0x40u, kCarPosition = 0x60u, kCarInfo = 0xCu, kBlownTires = 0x84Du, kCarSound = 0x854u;
constexpr std::uint32_t kVelocity = 0x30u, kAngular = 0x90u, kWheelSpin = 0x2B0u, kTouching = 0x310u, kTerrain = 0x314u, kCrossed = 0x324u,
                        kSlip = 0x334u, kTraction = 0x354u, kSpeed = 0x384u, kThrottle = 0x38Cu;
constexpr std::uint32_t kSoundBaseName = 0x330u, kSoundPrefix = 0x356u, kSoundIdleOffset = 0x35Eu;  // CarTypeInfo.Sound
constexpr std::uint32_t kPlayerCar = 4u, kCameraPosition = 0x40u;
// TerrainTypeInfo (0x90): Type +0x08, ShouldTireMakeRoadSound +0x0C; 33 of them
constexpr std::uint32_t kTerrainSize = 0x90u, kTerrains = 33u;
constexpr std::uint32_t kPuddle = 4u, kBoardwalk = 18u, kCobblestone = 19u, kMetalGrate = 30u, kPothole = 31u;
// the release's globals (beta in brackets): bSnd 0x00332370 (0x00329320; bSound: m_fCategoryVolumes[16] +0x0C), TireNoisePitchScale
// 0x00331988 (0x003289C8), SoundEnabled 0x0032FEE0, CarSoundEnabled 0x00330908, RoadNoiseEnabled 0x00331978, CarDamageSoundEnabled
// 0x00330904; TireSoundAzimuth (0x00329450, 0x2000; not found in the release's map: the beta's value)
constexpr std::uint32_t kBSnd = 0x00332370u, kTireNoisePitchScale = 0x00331988u, kSoundEnabled = 0x0032FEE0u, kCarSoundEnabled = 0x00330908u,
                        kRoadNoiseEnabled = 0x00331978u, kCarDamageSoundEnabled = 0x00330904u;
constexpr std::uint16_t kTireSoundAzimuth = 0x2000u;
// BasePlayerCarSound::SoundEnvelope: 1.3 at the source, nothing past 260 m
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
float category(std::uint32_t c) {  // bSound::GetCategoryVolume
    const std::uint32_t snd = ps2::ld32(kBSnd);
    return snd && c < 16 ? ldf(snd + 0x0Cu + 4u * c) : 1.0f;
}
// the sound driver's pan of an azimuth (GetPanFromAzimuth), -127 .. 127
int pan_of(std::uint16_t azimuth) {
    if (azimuth < 0x4001u) return static_cast<int>(azimuth) * 127 >> 14;
    if (azimuth < 0xC000u) return azimuth < 0x8000u ? static_cast<int>(0x8000u - azimuth) * 127 >> 14 : -(static_cast<int>(azimuth - 0x8000u) * 127 >> 14);
    return -(static_cast<int>(0x10000u - azimuth) * 127 >> 14);
}

// the loops a tyre object keeps and its one-shots, with EA's samples (all SOUND\INGAME; category 1, BottomOut -1)
enum Loop { kRoadNoise, kDirtNoise, kRoadSkid, kDirtSkid, kSquall, kDirtSquall, kBurnOut, kScrape, kLoops };
enum Shot { kFlop, kBottomOut, kMetal, kHole, kBusted, kShots };
constexpr const char *kLoopSample[kLoops] = {"RoadNoise", "GravelNoise", "LongitudinalSkid", "GravelSkid", "SquallSkid", "GravelSkid", "BurnOutPeel", "CrashMetalScrape"};
constexpr const char *kShotSample[kShots] = {"TireFlop", "BottomOut", "MetalBump", "TireFlop", "TireFlat"};

struct Playing {
    bool on = false;
    float volume = 0, pitch = 0;  // as bSample::SetVolume / SetPitch take them (pitch in octaves: the game's ratio - 1)
    std::uint16_t azimuth = 0;    // added to the car's
    std::uint32_t serial = 0;     // one-shots: played again when it changes
};

// one PlayerTireSound (side 0: CARSIDE_FRONT / RIGHT, side 1: LEFT / REAR - the code's numbers, whatever the names)
struct Tyres {
    int side = 0;
    bool prev_road = true;        // PrevShouldMakeRoadNoise
    float squall = 0;             // CurrSquallVolume
    float squall_voice = 0;       // the squall sample's m_fCurrentVolume
    float locked = -1;            // LockedRearPitch
    bool front = true, rear = true;  // FrontTireTouching, RearTireTouching
    bool on_metal = false, on_hole = false;
    float thumper = 0;            // UpdateThumperTime
    Playing loops[kLoops], shots[kShots];
};

struct Car {
    std::uint32_t car = 0;
    Tyres tyres;                  // side 0 only: a split-screen player's car has one (BasePlayerCarSound: side 1 with one player only)
    float delay = 0;              // fOneShotTimeDelay (EA's is one for all its tyre objects: ours one a car, the game's untouched)
    float dist = 1;               // the player envelope's volume at the nearest camera
    float tyre_volume = 1;        // x the camera's TireVol (POVVolumeTable)
    std::uint32_t random = 0x2545F491u;
    Playing horn;
    std::uint32_t last_world = 0;
};
Car g_cars[native::players::kMaxPlayers];

// our own random numbers (BottomOut's pitch): never the game's SoundRandomSeed
float random(Car &c, float range) {
    c.random ^= c.random << 13, c.random ^= c.random >> 17, c.random ^= c.random << 5;
    return static_cast<float>(c.random & 0xFFFFFFu) / 16777216.0f * range;
}

void play(Playing &p, float volume, float pitch, std::uint16_t azimuth = 0) { p.on = true, p.volume = volume, p.pitch = pitch, p.azimuth = azimuth, ++p.serial; }

struct State {
    std::uint32_t s;  // the car's CarState
    bool touching(int w) const { return ps2::ld8(s + kTouching + static_cast<std::uint32_t>(w)) != 0; }
    std::uint32_t terrain(int w) const { return ps2::ld32(s + kTerrain + 4u * static_cast<std::uint32_t>(w)); }
    std::uint32_t crossed(int w) const { return ps2::ld32(s + kCrossed + 4u * static_cast<std::uint32_t>(w)); }
    float spin(int w) const { return ldf(s + kWheelSpin + 4u * static_cast<std::uint32_t>(w)); }
    float slip(int w, int xy) const { return ldf(s + kSlip + 8u * static_cast<std::uint32_t>(w) + 4u * static_cast<std::uint32_t>(xy)); }
    float traction(int w) const { return ldf(s + kTraction + 4u * static_cast<std::uint32_t>(w)); }
    float speed() const { return ldf(s + kSpeed); }
};
std::uint32_t terrain_type(std::uint32_t t) { return t < kTerrains ? ps2::ld32(game::TerrainTypeInfoTable + t * kTerrainSize + 0x08u) : 0u; }
bool road_sound(std::uint32_t t) { return t < kTerrains && ps2::ld8(game::TerrainTypeInfoTable + t * kTerrainSize + 0x0Cu) != 0; }

// BaseTireSound::UpdateTireImpact: a pair of wheels touching down again -> TireFlop, hard -> BottomOut too
void impact(Car &c, Tyres &t, const State &st, float volume) {
    const bool front = st.touching(t.side == 0 ? 1 : 0), rear = st.touching(t.side == 0 ? 3 : 2);
    bool landed = front && !t.front;
    if (!landed) {
        if (!rear) t.rear = false;
        else if (!t.rear) landed = true;
    }
    if (landed) {
        const float vz = ldf(st.s + kVelocity + 8u), ax = ldf(st.s + kAngular), ay = ldf(st.s + kAngular + 4u);
        const float f = (std::fabs(vz) * 0.3f + std::sqrt(ax * ax + ay * ay) * 0.8f) * 0.5f;
        if (ps2::ld32(kRoadNoiseEnabled)) {
            play(t.shots[kFlop], std::min(f, 1.0f) * volume, 0.0f);
            if (f > 0.9f) play(t.shots[kBottomOut], f * category(0) * volume * 0.8f, random(c, 0.7f) - 0.4f);
        }
        t.rear = rear;
    }
    t.front = front;
}

// PlayerTireSound::UpdateThumperTires: blown tyres / cobblestones thump (TireFlat), a blown tyre on the road scrapes its rim
void thumper(Tyres &t, const State &st, float volume, std::int8_t blown) {
    t.thumper -= ldf(game::WorldTimeElapsed);
    if (t.thumper <= 0.0f) {
        const float speed = std::fabs(st.speed());
        if (speed < 3.0f) t.thumper = 0.0f;
        else {
            if ((st.touching(t.side == 0 ? 1 : 0) || st.touching(t.side == 0 ? 2 : 3)) && ps2::ld32(kCarDamageSoundEnabled))
                play(t.shots[kBusted], volume, 0.0f, t.side != 0 ? static_cast<std::uint16_t>(-kTireSoundAzimuth) : kTireSoundAzimuth);
            t.thumper = std::max(1.9f / speed, 0.035f);
        }
    }
    Playing &scrape = t.loops[kScrape];
    if (blown > 0 && t.prev_road && (t.front || t.rear)) {
        const float speed = st.speed();
        scrape.on = true, scrape.volume = volume * speed * 0.04f, scrape.pitch = (speed * 0.004f + 1.4f) - 1.0f;
    } else scrape.on = false;
}

// PlayerTireSound::Update, one game step
void tyres(Car &c, Tyres &t, const State &st, float dist) {
    const int s = t.side;
    const std::uint32_t t1 = st.terrain(s == 0 ? 1 : 0), t2 = st.terrain(s == 0 ? 2 : 3);
    bool road = road_sound(t1) && road_sound(t2);
    // CalcTireNoiseVolume: the side's two wheels' spin
    const int a = s == 0 ? 1 : 0, b = s == 0 ? 2 : 3;
    float noise = (st.touching(a) ? std::fabs(st.spin(a)) * 0.0095f : 0.0f) + (st.touching(b) ? std::fabs(st.spin(b)) * 0.0095f : 0.0f);
    noise = std::min(noise * 0.5f, 1.0f);
    if (terrain_type(t1) == kPuddle || terrain_type(t2) == kPuddle) road = t.prev_road;
    else t.prev_road = road;
    noise *= dist;
    // the terrain one-shots (TerrainOneShot::Update), one gap of 0.3 s between them
    if (c.delay > 0.0f) c.delay -= ldf(game::WorldTimeElapsed);
    auto one_shot = [&](std::uint32_t type, bool &on, Playing &p, float volume, float pitch) {
        if (st.crossed(s == 0 ? 0 : 3) == type || st.crossed(s == 0 ? 1 : 2) == type) {
            if (!on && !(c.delay > 0.0f)) play(p, volume, pitch - 1.0f), on = true, c.delay = 0.3f;
        } else on = false;
    };
    one_shot(kMetalGrate, t.on_metal, t.shots[kMetal], dist * 1.3f, 1.0f);
    one_shot(kPothole, t.on_hole, t.shots[kHole], dist * 1.5f, 0.8f);
    const std::int8_t blown = static_cast<std::int8_t>(ps2::ld8(c.car + kBlownTires));
    if (terrain_type(t1) == kCobblestone || terrain_type(t2) == kBoardwalk || blown > 0) thumper(t, st, dist, blown);
    else t.thumper = 0.0f, t.loops[kScrape].on = false;
    impact(c, t, st, dist);
    // the skid (CalcTireSkidVolumeAndPitch): the slip of the side's two wheels
    auto slip = [&](int w) {
        const float v = st.touching(w) ? std::hypot(st.slip(w, 0), st.slip(w, 1)) : 0.0f;
        return v < 0.25f ? 0.0f : v;
    };
    float skid = 0.0f, pitch = 1.0f;
    if (s == 1) {
        const float m = (slip(2) + slip(3)) * 0.5f;
        if (m < 0.01f) t.locked = -1.0f;
        else {
            skid = m * 0.3f;
            if (t.locked == -1.0f) t.locked = std::clamp(0.06f * m, 1.0f, 1.2f);
            pitch = t.locked;
        }
    } else {
        const float m = (slip(0) + slip(1)) * 0.5f;
        skid = m * 0.4f, pitch = std::clamp(0.07f * m, 1.0f, 1.25f);
    }
    if (!road) pitch = (s == 0 ? 0.15f : 0.0f) + 1.0f;
    skid = std::clamp(skid * dist, 0.0f, road ? 3.5f : 2.75f);
    Playing &on_skid = t.loops[road ? kRoadSkid : kDirtSkid];
    t.loops[road ? kDirtSkid : kRoadSkid].on = false;
    on_skid.on = skid > 0.0f, on_skid.volume = skid, on_skid.pitch = pitch - 1.0f;
    // the squall (UpdateSquall, CalcTireSquallVolumeAndPitch): traction used past 0.7 at speed
    float want = 0.0f;
    const float speed = std::fabs(st.speed());
    if (speed >= 11.0f) {
        const int p = s == 0 ? 0 : 1, q = s == 0 ? 3 : 2;
        const float u = ((st.touching(p) ? std::fabs(st.traction(p)) : 0.0f) + (st.touching(q) ? std::fabs(st.traction(q)) : 0.0f)) * 0.5f;
        want = std::min(u > 0.7f ? u * 1.975f : 0.0f, 1.0f);
    }
    if (want < t.squall) t.squall = std::max(want, t.squall - 0.15f);
    else if (want > t.squall) t.squall = std::min(want, t.squall + 0.075f);
    const float squall = t.squall * dist, squall_pitch = st.speed() * 0.01015f + (s == 0 ? 0.15f : 0.0f);
    Playing &on_squall = t.loops[road ? kSquall : kDirtSquall];
    t.loops[road ? kDirtSquall : kSquall].on = false;
    if (squall > 0.0f) {
        if (!on_squall.on) t.squall_voice = squall;
        t.squall_voice = t.squall_voice + 0.05f < squall ? t.squall_voice + 0.05f : t.squall_voice - 0.05f > squall ? t.squall_voice - 0.05f : squall;  // smooth<float>
        on_squall.on = true, on_squall.volume = t.squall_voice, on_squall.pitch = squall_pitch - 1.0f;
    } else on_squall.on = false;
    // the burnout peel: wheels spinning on the road at low speed
    const float spin = (st.slip(2, 0) + st.slip(3, 0)) * 0.5f + (st.slip(0, 0) + st.slip(1, 0)) * 0.5f;
    Playing &peel = t.loops[kBurnOut];
    if (road && ldf(st.s + kThrottle) > 0.2f && spin > 3.0f && st.speed() < 30.0f)
        peel.on = true, peel.volume = std::min(spin * 0.0625f, 3.0f) * dist, peel.pitch = s == 0 ? 0.15f : 0.0f;
    else peel.on = false;
    // the road / gravel noise (CalcTireNoisePitch: the faster of the two wheels)
    Playing &rn = t.loops[kRoadNoise], &dn = t.loops[kDirtNoise];
    if (road) {
        const float fast = std::max(st.touching(a) ? std::fabs(st.spin(a)) : 0.0f, st.touching(b) ? std::fabs(st.spin(b)) : 0.0f);
        rn.on = ps2::ld32(kRoadNoiseEnabled) != 0, rn.volume = noise, rn.pitch = ldf(kTireNoisePitchScale) * fast + (s == 0 ? 0.15f : 0.0f) - 1.0f;
        dn.on = false;
    } else {
        dn.on = ps2::ld32(kRoadNoiseEnabled) != 0, dn.volume = noise, dn.pitch = (1.0f + (s == 0 ? 0.15f : 0.0f)) - 1.0f;
        rn.on = false;
    }
}

bool enabled() {
    static const bool on = [] { const char *v = std::getenv("NFS_AUDIO_CARS4"); return !v || *v != '0'; }();
    return on;
}

// a voice of ours from a Playing and its sample
void voice(std::vector<Voice> &out, const Playing &p, const native::carsound::Sample *sample, bool looped, std::uint32_t id, int player, std::uint16_t azimuth, float cat,
           const float pos[3], std::uint32_t kind) {
    if (!sample || (looped && !p.on) || (!looped && !p.serial)) return;
    Voice v;
    v.id = id, v.serial = looped ? 0u : p.serial;
    v.pcm = sample->pcm.data(), v.length = static_cast<std::uint32_t>(sample->pcm.size()), v.loop = static_cast<std::uint32_t>(sample->loop);
    v.looping = looped ? 1u : 0u, v.start = 0;
    v.rate = sample->rate * std::exp2(std::clamp(p.pitch, -4.0f, 4.0f));
    // bSample::CalcVolume -> the chip: volume x the patch's x the category's (0x3FFF = full; the chip holds no more)
    v.gain = std::clamp(p.volume * sample->volume * cat, 0.0f, 1.0f);
    v.pan = static_cast<float>(pan_of(static_cast<std::uint16_t>(azimuth + p.azimuth))) / 127.0f;
    std::copy(pos, pos + 3, v.position);
    v.positioned = 1, v.owner = player, v.kind = kind;
    out.push_back(v);
}

}  // namespace

void frame(bool racing) {
    static std::vector<Voice> out;
    out.clear();
    const int slots = native::players::moved() ? native::players::kMaxPlayers : 2;
    int players = 0;
    for (int n = 0; n < slots; ++n) players += ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n)) ? 1 : 0;
    const std::uint32_t coordinator = ps2::ld32(game::pRaceCoordinator);
    const bool paused = coordinator && ps2::ld32(coordinator) == 6;
    const bool on = enabled() && racing && native::modern_mode::on() && players >= 3 && ps2::ld32(kSoundEnabled) && ps2::ld32(kCarSoundEnabled);
    if (!on) {
        for (Car &c : g_cars) c = Car{};
        native::audio::set_voices(kCarVoices, out);
        return;
    }
    const bool four = slots > 3 && ps2::ld32(native::players::by_number() + 12u) != 0;
    const std::uint16_t side = ps2::ld16(game::CarSoundMultiPlayerAzimuth);
    const std::uint32_t world = ps2::ld32(game::WorldTimeFrames);
    for (int n = 2; n < slots; ++n) {
        const std::uint32_t player = ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n));
        const std::uint32_t car = player ? ps2::ld32(player + kPlayerCar) : 0, info = car ? ps2::ld32(car + kCarInfo) : 0;
        Car &c = g_cars[n];
        if (!info) { c = Car{}; continue; }
        if (c.car != car) c = Car{}, c.car = car, c.random ^= car, c.last_world = world;
        const float pos[3] = {ldf(car + kCarPosition), ldf(car + kCarPosition + 4u), ldf(car + kCarPosition + 8u)};
        const bool stepped = world != c.last_world;
        c.last_world = world;
        if (paused) continue;  // (the game's car sounds pause too: ours stop)
        if (stepped) {
            // Sound3d::Update with the player envelope: the nearest player's camera (sound4.cpp's GetDistToClosestCamera)
            float d = -1.0f;
            for (int k = 0; k < native::players::kMaxPlayers; ++k)
                if (const std::uint32_t cam = native::sound4::player_camera(k)) {
                    const float dx = pos[0] - ldf(cam + kCameraPosition), dy = pos[1] - ldf(cam + kCameraPosition + 4u), dz = pos[2] - ldf(cam + kCameraPosition + 8u);
                    const float e = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d < 0.0f || e < d) d = e;
                }
            if (d < 0.0f) d = 0.0f;
            const float x = d / kEnvelopeCutOff;
            c.dist = d > kEnvelopeCutOff ? 0.0f : std::min(1.0f, kEnvelopeMax * (1.0f - std::sqrt(std::max(0.0f, 2.0f * x - x * x))));
            const int pov = std::clamp(static_cast<int>(static_cast<std::int8_t>(ps2::ld8(player + game::Player_PlayerSettings))), 0, 3);
            c.tyre_volume = ldf(game::POVVolumeTable + 12u * static_cast<std::uint32_t>(pov) + 8u);  // {Engine, Wind, Tire}
            const State st{car + kState};
            tyres(c, c.tyres, st, c.dist * c.tyre_volume);
            // the horn: while the game's HornSound3d for the car is on (StartHonkHorn -> Activate(1); its IsHonking)
            const std::uint32_t snd = ps2::ld32(car + kCarSound), horn = snd ? ps2::ld32(snd + 0x34u) : 0;
            c.horn.on = horn && ps2::ld8(horn) != 0, c.horn.volume = c.dist, c.horn.pitch = 0.0f;
        }
        // its voices: on its player's side of the screen (BasePlayerCarSound's PlayerAzimuth; player 3 of 3: the whole width)
        const std::uint16_t azimuth = (n == 2 && !four) ? 0 : (n & 1) ? side : static_cast<std::uint16_t>(-side);
        const std::uint32_t base = 0x10000u + (static_cast<std::uint32_t>(n) << 8);
        const float tyre_cat = category(1);
        {
            const Tyres &t = c.tyres;
            for (int k = 0; k < kLoops; ++k)
                voice(out, t.loops[k], native::carsound::bank_patch("InGame", kLoopSample[k]), true, base + (static_cast<std::uint32_t>(t.side) << 5) + static_cast<std::uint32_t>(k), n,
                      azimuth, tyre_cat, pos, 1);
            for (int k = 0; k < kShots; ++k)
                voice(out, t.shots[k], native::carsound::bank_patch("InGame", kShotSample[k]), false,
                      base + (static_cast<std::uint32_t>(t.side) << 5) + 16u + static_cast<std::uint32_t>(k), n, azimuth, k == kBottomOut ? 1.0f : tyre_cat, pos, 1);
        }
        // the horn: a player car's own, its bank's Prefix + "Horn" (GetHornSample), category 0
        static const native::carsound::Sample *fallback = native::carsound::bank_patch("InGame", "Horn01");
        const native::carsound::Sample *horn = native::carsound::bank_patch(ldstr(info + kSoundBaseName, kSoundPrefix - kSoundBaseName),
                                                                            ldstr(info + kSoundPrefix, kSoundIdleOffset - kSoundPrefix) + "Horn");
        voice(out, c.horn, horn ? horn : fallback, true, base + 0x80u, n, azimuth, category(0), pos, 2);
    }
    native::audio::set_voices(kCarVoices, out);
}

}  // namespace native::audio::car_voices
