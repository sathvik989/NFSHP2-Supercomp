// Native in-game audio, step S3 (audio_police.hpp): the sirens' model and our siren voices. The chip-backed side (counts, the
// chip's sirens taken out of the mix) is in Rust: native/rust_assets src/audio_police.rs.

#include "audio_police.hpp"

#include "native_audio.hpp"

#include "carsound/bank.hpp"
#include "carsound/mixer.hpp"
#include "game/game.hpp"
#include "modern_mode.hpp"
#include "players.hpp"
#include "sound4.hpp"

#include "ps2/disc.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(NFS_RUST_ASSETS_BUILT)
extern "C" {
void nfs_police_configure(const char *dump);
void nfs_police_silence_sirens(bool on);
void nfs_police_sentence(const std::uint8_t *adpcm, std::size_t len, std::size_t last, std::uint32_t tag);
}
#endif

namespace ps2::iop {
extern std::uint8_t g_ram[];  // the IOP's 2 MB (runtime iop/iop.hpp), read here only
}

namespace native::audio::police {

namespace {

// ---- the game's data read here (release; police_events.md section 1, debuginfo/types.h) ----
constexpr std::uint32_t kWorldCarList = 0x0u;                   // World::CarList (bTList<Car>: Next at +0)
constexpr std::uint32_t kCarDriverNumber = 0xAu, kCarInfo = 0xCu, kCarDriver = 0x14u, kCarPosition = 0x60u;  // State.Position
constexpr std::uint32_t kCarSirenMode = 0x838u, kCarSound = 0x854u;  // TheSirenMode (beta +0x834), pBaseCarSound (beta +0x850)
constexpr std::uint32_t kInfoUsageType = 0x538u, kUsageCop = 1u;
constexpr std::uint32_t kDriverType = 0x8u, kDriverPlayer = 1u;
constexpr std::uint32_t kSoundActivated = 0x0u, kSoundSiren = 0x38u;  // BaseCarSound: Sound3d::Activated, SirenSound
constexpr std::uint32_t kSirenCurrent = 0x254u;                        // SirenSound3d::CurrentSiren
constexpr std::uint32_t kViewSize = 0x80u, kViewCamera = 0x38u, kCamPosition = 0x40u, kCamDirection = 0x50u;  // Camera CurrentKey
constexpr std::uint32_t kSpeedOfSound = 0x00331890u;                  // float SpeedOfSound (beta 0x003288D8)
constexpr std::uint32_t kPitchTable = 0x00327A80u;                    // PitchTable_PlusMinus2Octaves u16[257] (0x1000 = 1)
constexpr std::uint32_t kBSound = 0x00332370u, kCategoryVolumes = 0xCu;  // bSound *bSnd; float category volumes[16] at +0xC (rel)
constexpr std::uint32_t kModeNone = 0, kModeBroken = 4;

// EA's numbers (police_events.md 1): SirenSound3d SwitchSirenTime, the envelopes, BaseAICarSound's x1.5
constexpr float kSwitchTime = 17.0f;
struct Envelope { float max, cutoff, coeff; };
constexpr Envelope kAIEnvelope{1.3f, 130.0f, 0.0076923f}, kPlayerEnvelope{1.3f, 260.0f, 1.0f / 260.0f};
constexpr float kAIVolumeScale = 1.5f;
constexpr float kFadeTime = 2.0f;  // (fix xfade) the crossfade's length
constexpr int kMaxSirens = 8;      // (fix slots) the loudest this many

bool env_on(const char *name) { const char *v = std::getenv(name); return v && *v && *v != '0'; }
float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }
bool ptr_ok(std::uint32_t p) { return p >= 0x00100000u && p < ps2::kRamSize && !(p & 3u); }

// ---- switches ----
enum Fix : unsigned { kXfade = 1, kSlots = 2, kDoppler = 4, kVolume = 8 };
const unsigned g_fixes = [] {
    const char *v = std::getenv("NFS_SIREN_FIX");
    if (!v || !*v || !std::strcmp(v, "0")) return 0u;
    const std::string s = v;
    if (s == "1" || s == "all") return 15u;
    unsigned f = 0;
    if (s.find("xfade") != std::string::npos) f |= kXfade;
    if (s.find("slots") != std::string::npos) f |= kSlots;
    if (s.find("doppler") != std::string::npos) f |= kDoppler;
    if (s.find("volume") != std::string::npos) f |= kVolume;
    return f;
}();

// ---- the samples: CopSiren01-03 from the disc's InGame bank (our own decode) ----
struct Siren {
    std::vector<float> pcm;
    std::size_t loop = 0;
    bool looped = false;
    std::uint32_t hz = 22050;
    std::uint16_t volume = 0x3FFF;  // the patch's (bSnd_GetPatchVolume: GetScaledVolume's first factor)
    mixer::Sound sound() const { return {pcm.data(), pcm.size(), looped ? loop : 0}; }
};
std::array<Siren, 3> g_siren;
bool g_samples = false;

std::uint32_t rd32(const std::vector<std::uint8_t> &d, std::size_t at) { std::uint32_t v; std::memcpy(&v, &d[at], 4); return v; }

// one SPU ADPCM sample from `at` to its end block (flags 1): looped when that block also has flag 2
void decode(const std::vector<std::uint8_t> &d, std::size_t at, std::size_t end, Siren &s) {
    static const int f0[5] = {0, 60, 115, 98, 122}, f1[5] = {0, 0, -52, -55, -60};
    int s1 = 0, s2 = 0;
    for (; at + 16 <= end; at += 16) {
        const int shift = d[at] & 0xF, filter = std::min(4, d[at] >> 4), flags = d[at + 1];
        if (flags & 4) s.loop = s.pcm.size();
        for (int i = 0; i < 28; ++i) {
            const int nib = (d[at + 2 + i / 2] >> ((i & 1) * 4)) & 0xF;
            int v = static_cast<std::int16_t>(nib << 12) >> shift;
            v += (s1 * f0[filter] + s2 * f1[filter] + 32) >> 6;
            v = std::clamp(v, -32768, 32767);
            s2 = s1, s1 = v;
            s.pcm.push_back(static_cast<float>(v) / 32768.0f);
        }
        if (flags & 1) {
            s.looped = (flags & 2) != 0;
            break;
        }
    }
    if (s.loop >= s.pcm.size()) s.loop = 0;
}

bool load_samples() {
    const auto msh = carsound::read_game_file("SOUND\\InGame.MSH"), msb = carsound::read_game_file("SOUND\\InGame.MSB");
    if (!msh || !msb || msh->size() < 12) {
        std::fprintf(stderr, "[police] SOUND\\InGame.MSH / .MSB not found on the disc: no native sirens\n");
        return false;
    }
    const std::uint32_t count = rd32(*msh, 8);
    std::vector<std::uint32_t> offsets;
    for (std::uint32_t i = 0; i < count && 12 + 52 * (i + 1) <= msh->size(); ++i) offsets.push_back(rd32(*msh, 12 + 52 * i + 0x28));
    int found = 0;
    for (std::uint32_t i = 0; i < offsets.size(); ++i) {
        const char *name = reinterpret_cast<const char *>(&(*msh)[12 + 52 * i]);
        for (int k = 0; k < 3; ++k) {
            const std::string want = "CopSiren0" + std::to_string(k + 1);
            if (strncmp(name, want.c_str(), 32) != 0) continue;
            std::size_t end = msb->size();
            for (const std::uint32_t o : offsets)
                if (o > offsets[i]) end = std::min<std::size_t>(end, o);
            Siren &s = g_siren[k];
            decode(*msb, offsets[i], end, s);
            std::uint16_t hz, volume;
            std::memcpy(&hz, &(*msh)[12 + 52 * i + 0x22], 2);
            std::memcpy(&volume, &(*msh)[12 + 52 * i + 0x24], 2);
            s.hz = hz ? hz : 22050, s.volume = volume;
            std::fprintf(stderr, "[police] %s: %zu samples at %u Hz (%.2f s), %s from %zu, patch volume 0x%04X\n", want.c_str(), s.pcm.size(), s.hz,
                         static_cast<double>(s.pcm.size()) / s.hz, s.looped ? "looped" : "one-shot", s.loop, s.volume);
            found += s.pcm.size() > 1;
        }
    }
    return found == 3;
}

// ---- the voices we publish (game thread) and play (the mixer's thread) ----
struct Voice {
    std::uint64_t id;  // the car, a restart count, the pattern: a new id starts at the sample's beginning
    int siren;
    double step;       // source frames an output sample
    float gain[2];     // left / right, a chip voice's volume (1 = full scale)
    bool play;         // heard (mixed into the output)
};
std::mutex g_lock;
std::vector<Voice> g_published;

// a 48 kHz 16-bit stereo WAV (the files for the lead)
struct Wav {
    std::FILE *f = nullptr;
    std::uint32_t frames = 0, synced = 0;
    explicit Wav(const std::string &path) {
        f = std::fopen(path.c_str(), "wb");
        if (f) header();
    }
    ~Wav() {
        if (f) header(), std::fclose(f);
    }
    void header() {
        const std::uint32_t bytes = frames * 4u;
        const std::uint32_t w[11] = {0x46464952u, 36u + bytes, 0x45564157u, 0x20746D66u, 16u, 0x00020001u, 48000u, 48000u * 4u, 0x00100004u, 0x61746164u, bytes};
        std::fseek(f, 0, SEEK_SET);
        std::fwrite(w, 4, 11, f);
        std::fseek(f, 0, SEEK_END);
        synced = frames;
    }
    void write(const float *lr, std::size_t n) {
        if (!f) return;
        std::vector<std::int16_t> s(n * 2);
        for (std::size_t i = 0; i < n * 2; ++i) s[i] = static_cast<std::int16_t>(std::clamp<long>(std::lrint(lr[i]), -32768, 32767));
        std::fwrite(s.data(), 2, s.size(), f);
        frames += static_cast<std::uint32_t>(n);
        if (frames - synced >= 48000) header();
    }
};
std::unique_ptr<Wav> g_wav_played, g_wav_model;

// the mixer's thread
struct Playing {
    double pos = 0;
    float gain[2] = {};
    bool seen = false, looped = false, fresh = true;
};

void mix(std::int32_t *lr, std::size_t frames) {
    static std::vector<Voice> voices;
    static std::unordered_map<std::uint64_t, Playing> playing;
    static std::vector<float> played, model;
    {
        std::lock_guard<std::mutex> hold(g_lock);
        voices = g_published;
    }
    played.assign(frames * 2, 0.0f);
    model.assign(frames * 2, 0.0f);
    for (auto &p : playing) p.second.seen = false;
    for (const Voice &v : voices) {
        const Siren &s = g_siren[static_cast<std::size_t>(v.siren)];
        if (s.pcm.size() < 2) continue;
        Playing &p = playing[v.id];
        p.seen = true;
        const mixer::Sound sound = s.sound();
        const double n = static_cast<double>(sound.length), span = n - static_cast<double>(sound.loop);
        const float from[2] = {p.fresh ? 0.0f : p.gain[0], p.fresh ? 0.0f : p.gain[1]};
        p.fresh = false;
        for (std::size_t i = 0; i < frames; ++i) {
            const float t = static_cast<float>(i + 1) / static_cast<float>(frames);
            const float x = mixer::resample(sound, p.pos, v.step, p.looped) * 32767.0f;
            const float l = x * (from[0] + (v.gain[0] - from[0]) * t), r = x * (from[1] + (v.gain[1] - from[1]) * t);
            model[i * 2] += l, model[i * 2 + 1] += r;
            if (v.play) played[i * 2] += l, played[i * 2 + 1] += r;
            p.pos += v.step;
            while (p.pos >= n) p.pos -= span, p.looped = true;  // (a one-shot starts again: EA's IsPlaying false -> Play)
        }
        p.gain[0] = v.gain[0], p.gain[1] = v.gain[1];
    }
    for (auto it = playing.begin(); it != playing.end();) it = it->second.seen ? std::next(it) : playing.erase(it);
    for (std::size_t i = 0; i < frames * 2; ++i) lr[i] += static_cast<std::int32_t>(std::lrint(played[i]));
    if (g_wav_played) g_wav_played->write(played.data(), frames);
    if (g_wav_model) g_wav_model->write(model.data(), frames);
}

// ---- the model (game thread) ----
struct State {
    int siren = 0;              // the pattern playing (EA's CurrentSiren at first sight, then ours)
    float timer = kSwitchTime;  // SwitchSirenTime
    bool sounding = false;      // EA: the current sample holds a voice
    std::uint32_t restart = 0;  // counts EA's Play calls (a new voice id each)
    int fading = -1;            // (fix xfade) the pattern fading out, and how far
    float fade = 0;
    std::uint32_t fading_restart = 0;
    float distance = -1, velocity = 0;  // Sound3d's SndToCameraDistance / Velocity
    int nearest = -1;
    float smooth_velocity = 0;          // (fix doppler)
    float broken = 1, broken_target = 1;
    bool seen = false;
};
std::map<std::uint32_t, State> g_cars;
std::uint32_t g_world = 0, g_world_frames = 0, g_still = 0;
std::uint32_t g_rng = 0x2545F491u;  // ours (never the game's SoundRandomSeed)
float rnd(float range) {
    g_rng ^= g_rng << 13, g_rng ^= g_rng >> 17, g_rng ^= g_rng << 5;
    return range * static_cast<float>(g_rng >> 8) / 16777216.0f;
}

struct Camera { float p[3], d[2]; };

// GetPanFromAzimuth (rel 0x002697E0): a 16-bit azimuth to the sound driver's pan, -127 .. 127
int pan_from_azimuth(std::uint16_t a) {
    int v;
    if (a < 0x4001) v = a * 0x7F;
    else if (a < 0xC000) v = (0x8000 - a) * 0x7F;
    else v = (0x10000 - a) * -0x7F;
    if (v < 0) v += 0x3FFF;
    return static_cast<std::int8_t>(v >> 14);
}

// CalcPitch (rel 0x00273850) for an offset within +-2 octaves, then SOUND_HzToSPU: the chip's pitch step
double chip_step(std::uint32_t hz, float offset) {
    offset = std::clamp(offset, -1.99f, 1.99f);
    const int i = static_cast<int>((offset + 2.0f) * 64.0f);
    const float scale = static_cast<float>(ps2::ld16(kPitchTable + 2u * static_cast<std::uint32_t>(i + 1))) * 0.00024414062f;
    const std::uint32_t h = static_cast<std::uint32_t>(static_cast<float>(hz) * scale);
    return static_cast<double>(std::min<std::uint32_t>((h << 12) / 48000u, 0x3FFF)) / 4096.0;
}

void publish_frame() {
    std::vector<Voice> out;
    auto done = [&] {
        std::lock_guard<std::mutex> hold(g_lock);
        g_published = std::move(out);
    };
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (world != g_world) g_cars.clear(), g_world = world;
    if (!ptr_ok(world)) return done();
    // the world's clock (WorldTimeFrames, 1/60 s): paused (still for half a second) -> silent, as the game mutes its sounds
    const std::uint32_t wf = ps2::ld32(game::WorldTimeFrames);
    const float dt = static_cast<float>(static_cast<std::int32_t>(wf - g_world_frames)) / 60.0f;
    g_world_frames = wf;
    g_still = dt > 0.0f ? 0 : g_still + 1;
    if (dt < 0.0f || dt > 1.0f) return done();
    if (g_still > 30) return done();
    // the listeners: every player's camera (players 3 / 4: sound4.cpp's views), else view 1's
    int players = 0;
    for (int n = 0; n < native::players::kMaxPlayers; ++n)
        if (ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n))) players = n + 1;
    std::vector<Camera> cams;
    for (int n = 0; n < std::max(players, 1); ++n) {
        std::uint32_t cam = n < players ? native::sound4::player_camera(n) : 0;
        if (!cam && n == 0) cam = ps2::ld32(game::eViews + kViewSize + kViewCamera);
        if (!ptr_ok(cam)) continue;
        cams.push_back({{ldf(cam + kCamPosition), ldf(cam + kCamPosition + 4), ldf(cam + kCamPosition + 8)},
                        {ldf(cam + kCamDirection), ldf(cam + kCamDirection + 4)}});
    }
    if (cams.empty()) return done();
    // the game's two cameras (GetActiveCameras) unless 3-4 players race (sound4.cpp: all of theirs)
    const std::size_t heard = players >= 3 ? cams.size() : std::min<std::size_t>(cams.size(), 2);
    const bool modern = native::modern_mode::on();
    const unsigned fixes = modern ? g_fixes : 0u;
    const float sound_speed = std::max(1.0f, ldf(kSpeedOfSound));
    const std::uint16_t side = ps2::ld16(game::CarSoundMultiPlayerAzimuth);
    // bSample::GetScaledVolume: the patch's volume x the category's (category 0, in-game SFX: the options' level x the ducker)
    const std::uint32_t bsnd = ps2::ld32(kBSound);
    const float category = ptr_ok(bsnd) ? ldf(bsnd + kCategoryVolumes) : 1.0f;
    static float said = -1;
    if (std::fabs(category - said) > 0.05f) said = category, std::fprintf(stderr, "[police] the in-game SFX category volume: %.3f\n", static_cast<double>(category));
    float pan_law[256];
    for (std::uint32_t i = 0; i < 256; ++i) pan_law[i] = static_cast<float>(ps2::ld16(game::bSnd_nArraydBPanTable + 2u * i));
    for (auto &c : g_cars) c.second.seen = false;
    struct Pending { Voice v; float loud; };
    std::vector<Pending> list;
    std::uint32_t node = ps2::ld32(world + kWorldCarList);
    for (int guard = 0; ptr_ok(node) && node != world + kWorldCarList && guard < 96; ++guard, node = ps2::ld32(node)) {
        const std::uint32_t car = node, info = ps2::ld32(car + kCarInfo);
        if (!ptr_ok(info) || ps2::ld32(info + kInfoUsageType) != kUsageCop) continue;
        const std::uint32_t mode = ps2::ld32(car + kCarSirenMode);
        const std::uint32_t driver = ps2::ld32(car + kCarDriver), sound = ps2::ld32(car + kCarSound);
        const bool player = ptr_ok(driver) && ps2::ld32(driver + kDriverType) == kDriverPlayer;
        const int number = static_cast<std::int16_t>(ps2::ld16(car + kCarDriverNumber));
        // players 3 / 4 (driver numbers 2 / 3) have no chip siren: Car::Car gives them an AI car sound never activated
        const bool chipless = player && number >= 2;
        auto [it, fresh] = g_cars.try_emplace(car);
        State &s = it->second;
        s.seen = true;
        if (fresh && ptr_ok(sound) && ptr_ok(ps2::ld32(sound + kSoundSiren)))
            s.siren = static_cast<int>(std::min<std::uint32_t>(ps2::ld32(ps2::ld32(sound + kSoundSiren) + kSirenCurrent), 2u));
        // Sound3d::Update: the distance to the nearest camera, its change a second (kept under 80 m/s), the envelope
        const float x = ldf(car + kCarPosition), y = ldf(car + kCarPosition + 4), z = ldf(car + kCarPosition + 8);
        float d = -1;
        int near = 0;
        for (std::size_t k = 0; k < heard; ++k) {
            const float dx = x - cams[k].p[0], dy = y - cams[k].p[1], dz = z - cams[k].p[2], e = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d < 0 || e < d) d = e, near = static_cast<int>(k);
        }
        if (dt > 0.0f) {
            const float v = s.distance < 0 ? 0.0f : (d - s.distance) / dt;
            if (std::fabs(v) < 80.0f) s.velocity = v;
            // (fix doppler) a smoothed speed: a camera cut or a change of the nearest camera is no movement
            const bool jump = s.distance < 0 || near != s.nearest || std::fabs(v) >= 80.0f;
            if (!jump) s.smooth_velocity += (v - s.smooth_velocity) * std::min(1.0f, dt / 0.25f);
            s.distance = d, s.nearest = near;
        }
        const Envelope &env = player ? kPlayerEnvelope : kAIEnvelope;
        float volume = 0;
        if (d <= env.cutoff) {
            const float dc = d * env.coeff;
            volume = std::min(1.0f, env.max * (1.0f - std::sqrt((d + d) * env.coeff - dc * dc)));
        }
        if (!player && !(fixes & kVolume)) volume *= kAIVolumeScale;  // BaseAICarSound::Update
        // ComputeAzimuth: one player, the true angle to view 1's camera; two, +-CarSoundMultiPlayerAzimuth by the nearest of
        // the players' cameras (only the first's is negative); 3-4 (sound4.cpp): the nearest camera's column, player 3 of 3 centred
        std::uint16_t az = 0;
        if (players < 2) {
            const Camera &c = cams[0];
            float fx = x - c.p[0], fy = y - c.p[1];
            const float len = std::sqrt(fx * fx + fy * fy);
            if (len > 0) fx /= len, fy /= len;
            const float sn = std::clamp(fx * c.d[0] + fy * c.d[1], -1.0f, 1.0f);
            const int a = 0x4000 - static_cast<int>(std::lrint(std::asin(sn) * 32768.0f / static_cast<float>(M_PI)));
            az = static_cast<std::uint16_t>(-fy * c.d[0] + fx * c.d[1] < 0 ? -a : a);
        } else {
            int best = -1;
            float bd = 0;
            for (std::size_t k = 0; k < cams.size() && static_cast<int>(k) < players; ++k) {
                const float dx = cams[k].p[0] - x, dy = cams[k].p[1] - y, e = dx * dx + dy * dy;
                if (best < 0 || e < bd) best = static_cast<int>(k), bd = e;
            }
            if (players >= 3) {
                const bool four = players >= 4;
                az = (best & 1) ? side : static_cast<std::uint16_t>(-side);
                if (best == 2 && !four) az = 0;
            } else {
                az = best == 0 ? static_cast<std::uint16_t>(-side) : side;
            }
        }
        // is it heard? SirenSound3d::Update(mode): NONE stops; UpdateSirenSound stops it while the car's sound object is not
        // Activated (UpdateCarSounds' 6 / 3 nearest); volume 0 stops it
        const bool activated = chipless || (fixes & kSlots) || (ptr_ok(sound) && ps2::ld32(sound + kSoundActivated) != 0);
        const bool on = mode != kModeNone && activated && volume > 0.0f;
        if (!on) {
            s.sounding = false, s.fading = -1;
            continue;
        }
        // the 17 s switch (world time) and the restart of a sample that has no voice (EA: IsPlaying false -> timer 17, Play)
        if (!s.sounding) {
            s.sounding = true, s.timer = kSwitchTime, ++s.restart;
            if (chipless) std::fprintf(stderr, "[police] player %d's siren on (ours: the game has no voice for it)\n", number + 1);
        }
        if (dt > 0.0f && (s.timer -= dt) < 0.0f) {
            if (fixes & kXfade) s.fading = s.siren, s.fade = 0, s.fading_restart = s.restart;
            s.siren = (s.siren + 1) % 3, s.timer = kSwitchTime, ++s.restart;
        }
        // the pitch: Doppler, the broken siren's wobble (GetBrokenSirenPitch: a target 0.1 + Random(0.9) approached by 0.03 an update)
        float pitch = 1.0f - ((fixes & kDoppler) ? s.smooth_velocity : s.velocity) / sound_speed;
        if (mode == kModeBroken) {
            if (std::fabs(s.broken - s.broken_target) < 0.002f) s.broken_target = 0.1f + rnd(0.9f);
            for (float t = 0; t < dt; t += 1.0f / 60.0f) s.broken += (s.broken_target - s.broken) * 0.03f;
            pitch *= s.broken;
        } else {
            s.broken = s.broken_target = 1;
        }
        if (fixes & kDoppler) pitch = std::clamp(pitch, 0.8f, 1.2f);
        // the volume as the chip gets it: CalcVolume (x 16383, to an integer), GetVolumesFromPan (x the pan table >> 14), & 0x7FFF,
        // the chip's register x 2 as a signed 16-bit level; (fix volume) the same in floats, nothing wraps
        const int pan = pan_from_azimuth(az);
        const Siren &now = g_siren[static_cast<std::size_t>(s.siren)];
        const float scaled = static_cast<float>(now.volume) * category * 6.10389e-05f;
        float gain[2];
        for (int side_i = 0; side_i < 2; ++side_i) {
            const float law = pan_law[std::clamp(side_i == 0 ? 127 + pan : 127 - pan, 0, 255)];
            if (fixes & kVolume) {
                gain[side_i] = volume * scaled * law / 16384.0f;
            } else {
                const std::uint32_t reg = static_cast<std::uint16_t>(static_cast<std::int32_t>(volume * scaled * 16383.0f));
                const std::uint32_t lv = ((reg * static_cast<std::uint32_t>(law)) >> 14) & 0x7FFFu;
                gain[side_i] = static_cast<float>(static_cast<std::int16_t>(static_cast<std::uint16_t>(lv << 1))) / 32768.0f;
            }
        }
        const bool play = chipless || fixes != 0;
        auto id = [&](int siren, std::uint32_t restart) { return (static_cast<std::uint64_t>(car) << 32) | ((restart & 0x3FFFFFFFu) << 2) | static_cast<std::uint32_t>(siren); };
        const float loud = std::max(std::fabs(gain[0]), std::fabs(gain[1]));
        if (s.fading >= 0) {
            s.fade += dt / kFadeTime;
            if (s.fade >= 1.0f) {
                s.fading = -1;
            } else {
                const float out = std::cos(s.fade * 1.5707963f), in = std::sin(s.fade * 1.5707963f);
                const Siren &o = g_siren[static_cast<std::size_t>(s.fading)];
                list.push_back({{id(s.fading, s.fading_restart), s.fading, chip_step(o.hz, pitch - 1.0f), {gain[0] * out, gain[1] * out}, play}, loud});
                gain[0] *= in, gain[1] *= in;
            }
        }
        const Siren &c = g_siren[static_cast<std::size_t>(s.siren)];
        list.push_back({{id(s.siren, s.restart), s.siren, chip_step(c.hz, pitch - 1.0f), {gain[0], gain[1]}, play}, loud});
    }
    for (auto it = g_cars.begin(); it != g_cars.end();) it = it->second.seen ? std::next(it) : g_cars.erase(it);
    // (fix slots) the loudest kMaxSirens cars' voices (no cut-outs from EA's ranking, but no pile-up either)
    if (fixes & kSlots) {
        std::stable_sort(list.begin(), list.end(), [](const Pending &a, const Pending &b) { return a.loud > b.loud; });
        std::vector<std::uint32_t> cars;
        for (const Pending &p : list) {
            const std::uint32_t car = static_cast<std::uint32_t>(p.v.id >> 32);
            if (std::find(cars.begin(), cars.end(), car) == cars.end() && cars.size() < kMaxSirens) cars.push_back(car);
        }
        std::erase_if(list, [&](const Pending &p) { return std::find(cars.begin(), cars.end(), static_cast<std::uint32_t>(p.v.id >> 32)) == cars.end(); });
    }
    for (const Pending &p : list) out.push_back(p.v);
    done();
}

// ---- the speech stream: what STREAM (IOP) plays on its mono stream, read-only (STREAM_MAP.md 7) ----
constexpr std::uint32_t kIopStreamBuffer = 0xA61C0u, kStreamSize = 344u, kIopAdpcmFiles = 0xAA300u, kAdpcmFileSize = 36u;
std::uint32_t iop32(std::uint32_t a) { std::uint32_t v; std::memcpy(&v, ps2::iop::g_ram + (a & 0x1FFFFFu), 4); return v; }
std::uint16_t iop16(std::uint32_t a) { std::uint16_t v; std::memcpy(&v, ps2::iop::g_ram + (a & 0x1FFFFFu), 2); return v; }
std::uint8_t iop8(std::uint32_t a) { return ps2::iop::g_ram[a & 0x1FFFFFu]; }

// NFS_POLICE_STREAM_LOG=1: STREAM's stream slots and files whenever they change (the facts the speech player is built on)
void log_streams() {
    static const bool on = env_on("NFS_POLICE_STREAM_LOG");
    if (!on) return;
    static std::string last;
    std::string now;
    char line[512];
    for (std::uint32_t k = 0; k < 3; ++k) {
        const std::uint32_t b = kIopStreamBuffer + k * kStreamSize;
        std::snprintf(line, sizeof line, " [s%u spu 0x%X st %u ist %u file %u start %u seek %u playoff %u size %u fps %u chain %u/%u:", k, iop32(b), iop8(b + 44), iop8(b + 45),
                      iop32(b + 56), iop32(b + 28), iop32(b + 36), iop32(b + 40), iop32(b + 24), iop32(b + 296), iop8(b + 252), iop8(b + 254));
        now += line;
        for (std::uint32_t c = 0; c < std::min<std::uint32_t>(iop8(b + 254), 9u); ++c) {
            std::snprintf(line, sizeof line, " (%u %u %u %u)", iop16(b + 124 + 2 * c), iop32(b + 144 + 4 * c), iop32(b + 180 + 4 * c), iop32(b + 216 + 4 * c));
            now += line;
        }
        now += "]";
    }
    for (std::uint32_t f = 0; f < 10; ++f) {
        const std::uint32_t a = kIopAdpcmFiles + f * kAdpcmFileSize;
        if (!iop32(a + 4)) continue;
        std::snprintf(line, sizeof line, " {f%u id %u size %u off %u playoff %u playsize %u lsn %u src %u}", f, iop32(a), iop32(a + 4), iop32(a + 8), iop32(a + 12), iop32(a + 16), iop32(a + 20), iop32(a + 24));
        now += line;
    }
    const std::uint32_t sed = ps2::ld32(0x00330EA8u);  // cSEDWedge *g_pCopSED
    if (ptr_ok(sed)) {
        std::snprintf(line, sizeof line, " <sed %u segs", ps2::ld32(sed + 0x78));
        now += line;
        for (std::uint32_t i = 0; i < 10; ++i) {
            const std::uint32_t g = ps2::ld32(sed + 0x44 + 4 * i);
            if (!ptr_ok(g)) break;
            std::snprintf(line, sizeof line, " %u+%u", ps2::ld32(g + 0x104), ps2::ld32(g + 0x108));
            now += line;
        }
        now += ">";
    }
    if (now != last) last = now, std::fprintf(stderr, "[police] streams f%llu:%s\n", static_cast<unsigned long long>(ps2::frame_count()), now.c_str());
}

// The sentence STREAM is about to play on its mono stream (the speech: cSEDWedge::PlaySentence chains its segments, each
// {DAT.PCK offset + 0x30, size - 0x30}), its data read by us from the disc and handed to the core (src/audio_police.rs), which
// plays it on the chip's stream voice at its key-on. Which segments: the EE's m_pSegment[] in order (PlaySentence resets
// m_nSegmentCount to 0, the objects keep their offsets), how many: STREAM's slot - ChainCount + 1 (the first and the chained
// ones, then the last as the slot's own file), each chained entry's FileSeek checked against the EE's segment.
constexpr std::uint32_t kCopSED = 0x00330EA8u;  // cSEDWedge *g_pCopSED (beta 0x00327F20)
constexpr std::uint32_t kSedSegments = 0x44u, kSedStatus = 0x78u, kSegOffset = 0x104u, kSegSize = 0x108u;
constexpr std::uint32_t kSpeechSpu = 0x25010u;  // STREAM's mono stream buffer (SPU bytes)

void speech_frame() {
    const std::uint32_t sed = ps2::ld32(kCopSED);
    if (!ptr_ok(sed) || ps2::ld32(sed + kSedStatus) != 2) return;
    std::uint32_t slot = 0;
    for (std::uint32_t k = 0; k < 4 && !slot; ++k)
        if (iop32(kIopStreamBuffer + k * kStreamSize) == kSpeechSpu) slot = kIopStreamBuffer + k * kStreamSize;
    if (!slot) return;
    const std::uint32_t chained = iop8(slot + 254);
    if (chained > 8) return;
    struct Seg { std::uint32_t offset, size; };
    std::vector<Seg> segs;
    for (std::uint32_t i = 0; i <= chained; ++i) {
        const std::uint32_t g = ps2::ld32(sed + kSedSegments + 4 * i);
        if (!ptr_ok(g)) return;
        const std::uint32_t off = ps2::ld32(g + kSegOffset), size = ps2::ld32(g + kSegSize);
        if (size <= 0x30u || size > (4u << 20)) return;
        if (i < chained && (iop32(slot + 144 + 4 * i) != off + 0x30u || iop32(slot + 216 + 4 * i) != size - 0x30u)) return;  // not this sentence (yet)
        segs.push_back({off + 0x30u, size - 0x30u});
    }
    if (chained == 0 && iop32(slot + 296) != segs[0].size) return;  // a single segment: the slot's own play size
    static std::vector<std::uint32_t> last;
    std::vector<std::uint32_t> key;
    for (const Seg &g : segs) key.push_back(g.offset), key.push_back(g.size);
    if (key == last) return;
    last = key;
    // the data pack's first sector: the slot's file (ADPCMFILE by ID: lsn)
    const std::uint32_t id = iop32(slot + 56);
    std::uint32_t lsn = 0;
    for (std::uint32_t f = 0; f < 10 && !lsn; ++f)
        if (iop32(kIopAdpcmFiles + f * kAdpcmFileSize) == id && iop32(kIopAdpcmFiles + f * kAdpcmFileSize + 4)) lsn = iop32(kIopAdpcmFiles + f * kAdpcmFileSize + 20);
    if (!lsn) return;
    std::vector<std::uint8_t> data;
    std::size_t last_at = 0;  // where the last segment starts (its end flag stops the chip's voice)
    for (const Seg &g : segs) {
        last_at = data.size();
        const std::uint32_t first = g.offset / ps2::disc::kSector, last_sector = (g.offset + g.size + ps2::disc::kSector - 1) / ps2::disc::kSector;
        std::vector<std::uint8_t> buf(static_cast<std::size_t>(last_sector - first) * ps2::disc::kSector);
        if (!ps2::disc::read(lsn + first, last_sector - first, buf.data())) return;
        const std::size_t at = g.offset - first * ps2::disc::kSector;
        data.insert(data.end(), buf.begin() + static_cast<std::ptrdiff_t>(at), buf.begin() + static_cast<std::ptrdiff_t>(at + g.size));
    }
    nfs_police_sentence(data.data(), data.size(), last_at, segs[0].offset);
}

}  // namespace

void frame() {
#if defined(NFS_RUST_ASSETS_BUILT)
    static const bool enabled = [] {
        const char *v = std::getenv("NFS_AUDIO_POLICE");
        return !(v && *v == '0');
    }();
    if (!enabled) return;
    static bool started = false;
    if (!started) {
        started = true;
        g_samples = load_samples();
        const char *dump = std::getenv("NFS_AUDIO_DUMP");
        if (dump && *dump) {
            g_wav_played = std::make_unique<Wav>(std::string(dump) + "/sirens_native.wav");
            g_wav_model = std::make_unique<Wav>(std::string(dump) + "/sirens_model.wav");
        }
        nfs_police_configure(dump);
        if (g_samples) mixer::add_client(mix);
        std::atexit([] { g_wav_played.reset(), g_wav_model.reset(); });
        std::fprintf(stderr, "[police] sirens: ours for players 3 / 4's cop cars%s\n",
                     g_fixes ? "; in Modern every cop's siren is ours with NFS_SIREN_FIX (the chip's left out)" : "");
    }
    log_streams();
    static const bool speech = [] { const char *v = std::getenv("NFS_AUDIO_SPEECH"); return !(v && *v == '0'); }();
    if (speech) speech_frame();
    if (!g_samples) return;
    // (Modern, a fix on) the chip's siren voices are left out of the mix: every siren is ours
    static bool silenced = false;
    const bool silence = g_fixes != 0 && native::modern_mode::on();
    if (silence != silenced) silenced = silence, nfs_police_silence_sirens(silence);
    publish_frame();
#endif
}

}  // namespace native::audio::police
