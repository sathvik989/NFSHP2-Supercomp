// Gran Turismo 3's engine sound for car 67 "Porsche 911 GT3" (the lead, 2026-11-10: GT3's hidden 996 GT3, po0001; its
// sound ported from GT3, not the 911 Turbo's). Modern mode, the player's car of type 67 only.
//
// The sound: GT3's two ENGN banks of the car, sound/engine/22803 (engine) and sound/normal0/22803 (exhaust, muffler 0, no
// turbo), taken from the lead's own disc with GT3-revisited's gt3tool ("gt3tool extract <iso> sound/engine/22803 <dir>",
// the same for sound/normal0/22803) into NFS_GT3_SOUND_DIR (default <data folder>/exports/po0001/
// raw/sound): never in git. GT3-revisited's docs/formats/sound.md documents the banks and how GT3 plays them:
//   - ENGN: +0x18 layer count, +0x1C layer table (16 bytes each: u16 base_rpm, s16 lo_rpm, s16 hi_rpm, s16 volume, u32
//     pitch (0x1000 = 44.1 kHz), u32 offset from the data), +0x14 the data offset; each layer one looped SPU ADPCM sample
//     (16-byte frames: shift | filter << 4, flags (4 loop start, 1 end, 2 repeat), 28 samples).
//   - per bank two voices: with lo <= rpm <= hi one layer alone, else the layers around rpm, equal-power crossfaded
//     (x = (rpm - lower.hi) / (upper.lo - lower.hi), gains sin / cos of x pi / 2); a layer plays at
//     pitch x rpm / base_rpm; its volume layer.volume / 16383 x the bank's level.
//   - the bank levels, every frame level = (level + target) / 2 with t = the throttle (0..1): exhaust min(127,
//     (1 + 3t) x 32 x 0.13), engine min(127, (|t - 0.375| + 0.375) x 127 x 0.13); the bank's volume level / 64 x the
//     camera's gain (view 2, the chase cameras: engine 1.0, exhaust 3.0).
// NFS's own engine for the car is silent (new_cars.cpp gives car 67 no engine sound region when these banks are here):
// the horn, skids, crashes and gear shifts stay the game's. The rpm and throttle are the car's (Car +0x40 CarState:
// Throttle +0x38C, RPM +0x390, both builds; never under its idle rpm); paused (the game's IsGameFlowPaused) the sound fades out.
// NFS_GT3_SOUND=0: off (the 911 Turbo's engine sound then). NFS_GT3_ENGINE_VOLUME (default 0.65, the lead's): the mix level.

#include "gt3_engine.hpp"
#include "paths.hpp"
#include "carsound/mixer.hpp"
#include "players.hpp"

#include "game/game.hpp"
#include "modern_mode.hpp"

#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace native::gt3_engine {

namespace {

constexpr double kOutRate = 48000.0;  // the SPU2's

struct Layer {
    int base = 0, lo = 0, hi = 0;
    float volume = 0;           // 0..1
    double rate = 0;            // Hz at base_rpm
    std::vector<float> pcm;     // -1..1
    std::size_t loop = 0;       // the loop's first sample
};
struct Bank {
    float trim = 1;   // x every layer's volume (Spec II's banks: kSpecIITrim)
    float xfade = 0;  // > 0: the crossfade's share of each gap between two recordings (Spec II's banks); 0: NFS_GT3_XFADE_RPM
    std::vector<Layer> layers;
};

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_GT3_SOUND"); return !(e && *e == '0'); }();
    return v && native::modern_mode::on();
}

// (the lead, 2026-11-10: the Pagani Zonda C12S, car 68, with its own Gran Turismo 3 sound) the cars with GT3 banks: their
// type, export folder (exports/<id>/raw/sound) and sound id (sound/engine/<n>, sound/normal0/<n>: gt3tool car's
// "sound <n> variant 0"); NFS_GT3_SOUND_DIR: the Porsche's folder only
struct SoundCar {
    std::int32_t type;
    const char *id, *bank, *name;
    const char *exhaust = "normal0";  // its exhaust bank's folder (GT3 / GT4: normal0..3 the muffler grades; race cars normal3)
};
constexpr SoundCar kSoundCars[] = {
    {67, "po0001", "22803", "the Porsche 911 GT3"},
    // (car 71, the BMW M3 GTR Race: Gran Turismo 4's banks, the same ENGN format; the racing exhaust; the lead, 2026-11-11:
    // through the NFS sound design made for the Porsche)
    {71, "bmw_0012", "20804", "the BMW M3 GTR", "normal0"},  // (the road car: its stock exhaust)
    // (H90) the rest of the lead's GT3 roster, GT3's own sounds (scripts/gt3_import.py batch; a tree without the game-derived
    // tables, or PS2_NO_DISC_TABLES: none)
#if __has_include("roster/gt3_engine_rows.inc") && !defined(PS2_NO_DISC_TABLES)
#include "roster/gt3_engine_rows.inc"
#endif
    // (car 68, the Zonda: only with NFS_GT_SPECII_ZONDA=1 and Spec II's bank, below; else the F50's NFS sound, the lead's choice)
    {68, "pg0002", "34301", "the Pagani Zonda C12S", "normal0"},
    {113, "mbnz0015", "10026", "the Mercedes-Benz 190 E 2.5-16 Evolution II", "normal0"},  // (H108) GT4's banks
    // (car 68, the Zonda: GT3's 34301 tried, the lead: "sounds terrible": it has the F50's NFS sound, new_cars.cpp)
};
constexpr int kNumSoundCars = static_cast<int>(sizeof kSoundCars / sizeof kSoundCars[0]);
// Gran Turismo 4 Spec II's sounds (the lead, 2026-12-13: "implementing the audio improvements introduced by the Gran Turismo 4
// Spec II mod for the GT4 cars. Just the audio of the cars"): the mod (v1.10, on the GT4 Online Public Beta) gives most cars a
// new ENGINE.soundNum - new recordings, banks 60000 and up, the same ENGN format - and one exhaust set for turbo and
// non-turbo cars, carsound/exh0..3/<n> (the muffler grade; its boot code renames the program's normal0..3 / turbo0..3
// folders). Each of our cars with a GT4 model plays its Spec II bank when the mod's volume is extracted
// (scripts/gt4_specii_sound.py --rows writes the table from the mod's SpecDB; exports/gt4_specii/extracted/carsound, or
// NFS_GT_SPECII_DIR); without it, or with NFS_GT_SPECII_SOUND=0, the banks above as before.
//   - Loudness: the mod's layer volumes go to 32767 where GT4's stop at 16383 (the SPU's full volume); measured through
//     this player (a layer's RMS x its volume) the mod's sets are +5.9 dB (engine) / +4.1 dB (exhaust) at the median over
//     our 33 cars, so one trim for all of them, NFS_GT_SPECII_VOLUME (0.63, -4 dB: the exhaust carries the mix), keeps the
//     level the lead set (NFS_GT3_ENGINE_VOLUME) and the mod's own balance between the two sets and between cars.
//   - Crossfades: the mod's recordings are named by their measured rpm (791, 1164, 3240, 5999, 8437 ...) with gaps to
//     2700 rpm, each a single point (lo = hi = base), made for GT4's crossfade over the whole gap. The 250 rpm window
//     made for GT3's 1000 rpm steps would hold one recording to 1.7 x its pitch and then switch: these banks crossfade
//     over NFS_GT_SPECII_XFADE (0.5) of each gap about its middle (1: GT4's own, the whole gap).
struct SpecIICar {
    std::int32_t type;
    const char *bank;
    int grade;  // carsound/exh<grade>: the muffler our row had (normal<n> / turbo<n>)
};
constexpr SpecIICar kSpecIICars[] = {
#if __has_include("roster/specii_sound_rows.inc") && !defined(PS2_NO_DISC_TABLES)  // (without it: the Zonda's row only)
#include "roster/specii_sound_rows.inc"
#endif
    {68, "60054", 0},  // (the Zonda C12S, zonda_c12s_00: NFS_GT_SPECII_ZONDA=1)
};
bool specii_on() {
    static const bool v = [] { const char *e = std::getenv("NFS_GT_SPECII_SOUND"); return !(e && *e == '0'); }();
    return v;
}
const SpecIICar *specii_car(std::int32_t type) {
    if (!specii_on()) return nullptr;
    for (const SpecIICar &c : kSpecIICars)
        if (c.type == type) return &c;
    return nullptr;
}
std::string specii_dir() {
    if (const char *e = std::getenv("NFS_GT_SPECII_DIR")) return e;
    return native::paths::exports() + "gt4_specii/extracted/carsound";
}

// (H160, the lead 2026-12-16) Ford Street Racing's engine set, the Ford GT90's (scripts/fsr_sound.py: exports/<id>/sound/engine.fsr): five loops - high and low revs, each
// on and off the throttle, and the tickover - blended as that game's ENGSND.DAT has them: each fades in and out over its own rpm points, its pitch a line through two
// rpms, and on top the lead's own rise, 1 at 1000 rpm to 1.75 at the redline ("75 baby")
constexpr SoundCar kFsrCars[] = {{139, "gt90", "engine.fsr", "the Ford GT90"}};
struct FsrLoop {
    int side = 0;
    float edit[4] = {}, rpm_a = 0, hz_a = 0, rpm_b = 0, hz_b = 0, volume = 0;
    std::vector<float> pcm;
    double pos = 0;
    float gain = 0;
    bool looped = false;
};
// the old players' straight line between two samples: NFS_GT3_SOUND_HQ=0 (to compare)
bool sound_hq() {
    static const bool v = [] { const char *e = std::getenv("NFS_GT3_SOUND_HQ"); return !(e && *e == '0'); }();
    return v;
}
std::vector<FsrLoop> g_fsr;
float g_fsr_higher = 1, g_fsr_from = 1000, g_fsr_redline = 8000;
std::atomic<float> g_fsr_gain{0}, g_fsr_load{0};
std::atomic<bool> g_fsr_on{false};

int sound_car(std::int32_t type) {
    static const bool zonda = [] { const char *e = std::getenv("NFS_GT_SPECII_ZONDA"); return e && *e == '1'; }();
    if (type == 68 && !(zonda && specii_on())) return -1;
    for (int i = 0; i < kNumSoundCars; ++i)
        if (kSoundCars[i].type == type) return i;
    return -1;
}

std::string sound_dir(const SoundCar &c) {
    if (const char *e = c.type == 67 ? std::getenv("NFS_GT3_SOUND_DIR") : nullptr) return e;
    return native::paths::exports() + c.id + "/raw/sound";
}

std::uint32_t rd32(const std::vector<std::uint8_t> &d, std::size_t at) { std::uint32_t v; std::memcpy(&v, &d[at], 4); return v; }
std::int16_t rd16(const std::vector<std::uint8_t> &d, std::size_t at) { std::int16_t v; std::memcpy(&v, &d[at], 2); return v; }

// one looped SPU ADPCM sample from `at` to its end frame
void decode(const std::vector<std::uint8_t> &d, std::size_t at, Layer &l) {
    static const int f0[5] = {0, 60, 115, 98, 122}, f1[5] = {0, 0, -52, -55, -60};
    int s1 = 0, s2 = 0;
    for (std::size_t frame = 0; at + 16 <= d.size() && frame < 1u << 16; at += 16, ++frame) {
        const int shift = d[at] & 0xF, filter = std::min(4, d[at] >> 4), flags = d[at + 1];
        if (flags & 4) l.loop = l.pcm.size();
        for (int i = 0; i < 28; ++i) {
            const int nib = (d[at + 2 + i / 2] >> ((i & 1) * 4)) & 0xF;
            int s = static_cast<std::int16_t>(nib << 12) >> shift;
            s += (s1 * f0[filter] + s2 * f1[filter] + 32) >> 6;
            s = std::clamp(s, -32768, 32767);
            s2 = s1, s1 = s;
            l.pcm.push_back(static_cast<float>(s) / 32768.0f);
        }
        if (flags & 1) break;  // the end frame (with 2: loops to the loop start)
    }
    if (l.loop >= l.pcm.size()) l.loop = 0;
}

bool load(const std::string &path, Bank &bank) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    const std::vector<std::uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.size() < 0x30 || std::memcmp(d.data(), "ENGN", 4) != 0) return false;
    const std::uint32_t data = rd32(d, 0x14), count = rd32(d, 0x18), table = rd32(d, 0x1C);
    for (std::uint32_t i = 0; i < count && table + 16 * (i + 1) <= d.size(); ++i) {
        const std::size_t e = table + 16 * i;
        Layer l;
        l.base = static_cast<std::uint16_t>(rd16(d, e)), l.lo = rd16(d, e + 2), l.hi = rd16(d, e + 4);
        l.volume = static_cast<float>(rd16(d, e + 6)) / 16383.0f;
        l.rate = static_cast<double>(rd32(d, e + 8)) * 44100.0 / 4096.0;
        decode(d, data + rd32(d, e + 12), l);
        if (!l.pcm.empty() && l.base > 0) bank.layers.push_back(std::move(l));
    }
    return !bank.layers.empty();
}

Bank g_banks[kNumSoundCars][2];  // per car: engine, exhaust
int g_state[kNumSoundCars] = {};  // 0 not tried, 1 loaded, -1 not there
std::atomic<int> g_current{-1};   // the car the mixer plays (set on the game's thread)

// what the mixer plays (set each frame on the game's thread)
std::atomic<float> g_rpm{0}, g_engine_gain{0}, g_exhaust_gain{0};
std::atomic<float> g_pitch{1};  // Doppler (frame): the voices' pitch x this
std::atomic<bool> g_playing{false};

// a bank's two voices (the mixer's thread only)
struct Voice {
    int layer = -1;
    double pos = 0;
    float gain = 0;  // smoothed
    bool looped = false;
};
struct Player {
    Voice v[2];
};
Player g_play[2];

// at: where in each gap between two recordings the crossfade sits (0 the lower one's rpm, 1 the upper one's)
void layers_for(const Bank &b, float rpm, float at, int &a, int &bi, float &ga, float &gb) {
    const int n = static_cast<int>(b.layers.size());
    a = bi = -1, ga = gb = 0;
    for (int i = 0; i < n; ++i)
        if (rpm >= static_cast<float>(b.layers[i].lo) && rpm <= static_cast<float>(b.layers[i].hi)) {
            a = i, ga = 1;
            return;
        }
    for (int i = 0; i + 1 < n; ++i) {
        const float lo_hi = static_cast<float>(b.layers[i].hi), up_lo = static_cast<float>(b.layers[i + 1].lo);
        if (rpm > lo_hi && rpm < up_lo) {
            // GT3 crossfades over the whole gap; two recordings whose harmonics do not quite meet then beat against each
            // other for its whole width (the lead, 2026-11-10: "irritating harmonics" at ~6000 rpm, the exhaust's 6000 ->
            // 6928 gap). Here only NFS_GT3_XFADE_RPM (default 250) around the gap's middle is shared; outside it one
            // recording plays alone, pitched as GT3 pitches it. 0: GT3's own, the whole gap.
            static const float rpm_width = [] { const char *e = std::getenv("NFS_GT3_XFADE_RPM"); return e ? static_cast<float>(std::atof(e)) : 250.0f; }();
            const float width = b.xfade > 0 ? std::max(250.0f, (up_lo - lo_hi) * b.xfade) : rpm_width;  // (Spec II's banks: a share of the gap)
            if (b.xfade > 0) at = 0.5f;
            const float mid = lo_hi + (up_lo - lo_hi) * at, half = width > 0 ? std::min(width, up_lo - lo_hi) * 0.5f : (up_lo - lo_hi) * 0.5f;
            const float x = std::clamp((rpm - (mid - half)) / (2.0f * half), 0.0f, 1.0f);
            a = i, bi = i + 1;
            ga = std::cos(x * 1.5707963f), gb = std::sin(x * 1.5707963f);
            if (x <= 0.0f) bi = -1, gb = 0;
            if (x >= 1.0f) a = i + 1, ga = 1, bi = -1, gb = 0;
            return;
        }
    }
    a = rpm < static_cast<float>(b.layers[0].lo) ? 0 : n - 1, ga = 1;
}

void mix_bank(const Bank &b, Player &p, float rpm, float at, float bank_gain, std::int32_t *lr, std::size_t frames) {
    int la, lb;
    float ga, gb;
    layers_for(b, rpm, at, la, lb, ga, gb);
    // voices follow the wanted layers: a voice keeps its layer when it is still wanted (its position kept)
    const int want[2] = {la, lb};
    const float wgain[2] = {ga, gb};
    for (int k = 0; k < 2; ++k) {
        int slot = -1;
        for (int s = 0; s < 2; ++s)
            if (p.v[s].layer == want[k] && want[k] >= 0) slot = s;
        if (slot < 0 && want[k] >= 0)
            for (int s = 0; s < 2; ++s)
                if (p.v[s].layer < 0 || (p.v[s].layer != want[0] && p.v[s].layer != want[1])) {  // (a free voice: -1 equalled an
                    // unwanted second layer's -1, so with one layer wanted none was ever started: no idle until the car moved)
                    p.v[s].layer = want[k], p.v[s].pos = static_cast<double>(b.layers[want[k]].loop), p.v[s].gain = 0, p.v[s].looped = false;
                    break;
                }
    }
    static const float master = [] { const char *e = std::getenv("NFS_GT3_ENGINE_VOLUME"); return e ? static_cast<float>(std::atof(e)) : 0.65f; }();  // (the lead, 2026-11-10: 65 %)
    for (Voice &v : p.v) {
        if (v.layer < 0) continue;
        const Layer &l = b.layers[v.layer];
        const float target = v.layer == la ? ga : v.layer == lb ? gb : 0.0f;
        const double step = l.rate * static_cast<double>(std::max(rpm, 200.0f)) / static_cast<double>(l.base) / kOutRate *
                            static_cast<double>(g_pitch.load(std::memory_order_relaxed));
        const float g0 = v.gain, g1 = target;
        const bool hq = sound_hq() && l.pcm.size() - l.loop > 1;
        const std::size_t n = l.pcm.size();
        for (std::size_t i = 0; i < frames; ++i) {
            const float g = g0 + (g1 - g0) * static_cast<float>(i + 1) / static_cast<float>(frames);
            float x;
            if (hq) x = native::mixer::resample({l.pcm.data(), n, l.loop}, v.pos, step, v.looped);
            else {
                const std::size_t at = static_cast<std::size_t>(v.pos);
                const float s0 = l.pcm[at % n], s1 = l.pcm[(at + 1) < n ? at + 1 : l.loop];
                x = s0 + (s1 - s0) * static_cast<float>(v.pos - static_cast<double>(at));
            }
            const float s = x * g * l.volume * b.trim * bank_gain * master * 32767.0f;
            lr[i * 2] += static_cast<std::int32_t>(s);
            lr[i * 2 + 1] += static_cast<std::int32_t>(s);
            v.pos += step;
            while (v.pos >= static_cast<double>(n)) v.pos -= static_cast<double>(n - l.loop), v.looped = true;
        }
        v.gain = g1;
        if (g1 <= 0.0f) v.layer = -1;
    }
    (void)wgain;
}

void mix(std::int32_t *lr, std::size_t frames) {
    const int car = g_current.load(std::memory_order_relaxed);
    if (car < 0 || g_state[car] <= 0) return;
    static int last_car = -1;
    if (car != last_car) {  // another car's banks: its voices start afresh
        for (Player &p : g_play)
            for (Voice &v : p.v) v.layer = -1;
        last_car = car;
    }
    const float rpm = g_rpm.load(std::memory_order_relaxed);
    const bool playing = g_playing.load(std::memory_order_relaxed);
    const float eg = playing ? g_engine_gain.load(std::memory_order_relaxed) : 0.0f, xg = playing ? g_exhaust_gain.load(std::memory_order_relaxed) : 0.0f;
    static float e_smooth = 0, x_smooth = 0;  // per batch toward the frame's levels (no clicks)
    e_smooth += (eg - e_smooth) * 0.05f, x_smooth += (xg - x_smooth) * 0.05f;
    if (e_smooth < 1e-4f && x_smooth < 1e-4f) {
        for (Player &p : g_play)
            for (Voice &v : p.v) v.layer = -1;
        return;
    }
    // where each set crosses to its next recording (the lead, 2026-11-10: the drone at 5700-6000 rpm, the engine's 6000 rpm
    // recording out of tune with the exhaust's: the engine set holds its lower recording until NFS_GT3_XFADE_ENGINE, 0.85,
    // of each gap, 5850 rpm between 5000 and 6000; the exhaust NFS_GT3_XFADE_EXHAUST, 0.5, the middle)
    static const auto env = [](const char *name, float dflt) { const char *e = std::getenv(name); return e ? static_cast<float>(std::atof(e)) : dflt; };
    static const float at_e = std::clamp(env("NFS_GT3_XFADE_ENGINE", 0.85f), 0.0f, 1.0f), at_x = std::clamp(env("NFS_GT3_XFADE_EXHAUST", 0.5f), 0.0f, 1.0f);
    // NFS_GT3_SOUND_WAV=<file>: this engine's own sound (before the game's mix; raw 48 kHz stereo s16, no header) for
    // checking a bank's level and clipping without ears: scripts/gt4_specii_sound.py --wav reads it
    static std::FILE *const wav = [] { const char *e = std::getenv("NFS_GT3_SOUND_WAV"); return e ? std::fopen(e, "wb") : nullptr; }();
    if (wav) {
        static std::vector<std::int32_t> own;
        own.assign(frames * 2, 0);
        mix_bank(g_banks[car][0], g_play[0], rpm, at_e, e_smooth, own.data(), frames);
        mix_bank(g_banks[car][1], g_play[1], rpm, at_x, x_smooth, own.data(), frames);
        static std::vector<std::int16_t> out;
        out.resize(frames * 2);
        for (std::size_t i = 0; i < frames * 2; ++i) lr[i] += own[i], out[i] = static_cast<std::int16_t>(std::clamp(own[i], -32768, 32767));
        std::fwrite(out.data(), 2, frames * 2, wav);
        return;
    }
    mix_bank(g_banks[car][0], g_play[0], rpm, at_e, e_smooth, lr, frames);
    mix_bank(g_banks[car][1], g_play[1], rpm, at_x, x_smooth, lr, frames);
}

void mix_fsr(std::int32_t *lr, std::size_t frames) {
    if (!g_fsr_on.load(std::memory_order_acquire)) return;
    static const float master = [] { const char *e = std::getenv("NFS_GT3_ENGINE_VOLUME"); return e ? static_cast<float>(std::atof(e)) : 0.65f; }();
    static float level = 0, load = 0, rpm = 0;
    level += ((g_playing.load(std::memory_order_relaxed) ? g_fsr_gain.load(std::memory_order_relaxed) : 0.0f) - level) * 0.05f;
    load += (g_fsr_load.load(std::memory_order_relaxed) - load) * 0.1f;
    const float want = g_rpm.load(std::memory_order_relaxed);
    rpm = level < 1e-3f ? want : rpm + (want - rpm) * 0.3f;
    if (level < 1e-4f) return;
    const float rise = 1.0f + (g_fsr_higher - 1.0f) * std::clamp((rpm - g_fsr_from) / (g_fsr_redline - g_fsr_from), 0.0f, 1.0f);
    const bool hq = sound_hq();
    for (FsrLoop &l : g_fsr) {
        float g = l.edit[1] > l.edit[0] ? std::clamp((rpm - l.edit[0]) / (l.edit[1] - l.edit[0]), 0.0f, 1.0f) : 1.0f;
        if (l.edit[3] > l.edit[2]) g *= std::clamp((l.edit[3] - rpm) / (l.edit[3] - l.edit[2]), 0.0f, 1.0f);
        if (l.side) g *= l.side == 1 ? load : 1.0f - load;
        const float from = l.gain, to = std::sqrt(g) * l.volume * level * master * 32767.0f;
        l.gain = to;
        if (from <= 0.0f && to <= 0.0f) continue;
        const float hz = l.rpm_b > l.rpm_a ? l.hz_a + (l.hz_b - l.hz_a) * (rpm - l.rpm_a) / (l.rpm_b - l.rpm_a) : l.hz_a;
        const double step = static_cast<double>(std::max(hz, 1000.0f) * rise * g_pitch.load(std::memory_order_relaxed)) / kOutRate;
        const std::size_t n = l.pcm.size();
        for (std::size_t i = 0; i < frames; ++i) {
            float s;
            if (hq) s = native::mixer::resample({l.pcm.data(), n, 0}, l.pos, step, l.looped);
            else {
                const std::size_t at = static_cast<std::size_t>(l.pos);
                s = l.pcm[at] + (l.pcm[at + 1 < n ? at + 1 : 0] - l.pcm[at]) * static_cast<float>(l.pos - static_cast<double>(at));
            }
            const std::int32_t v = static_cast<std::int32_t>(s * (from + (to - from) * static_cast<float>(i + 1) / static_cast<float>(frames)));
            lr[i * 2] += v, lr[i * 2 + 1] += v;
            l.pos += step;
            while (l.pos >= static_cast<double>(n)) l.pos -= static_cast<double>(n), l.looped = true;
        }
    }
}

bool fsr_loaded(std::int32_t type) {
    static int state = 0;
    for (const SoundCar &c : kFsrCars) {
        if (c.type != type) continue;
        if (state) return state > 0;
        state = -1;
        const std::string path = native::paths::exports() + c.id + "/sound/" + c.bank;
        std::ifstream f(path, std::ios::binary);
        char magic[4] = {};
        std::uint32_t count = 0;
        f.read(magic, 4), f.read(reinterpret_cast<char *>(&count), 4);
        if (!f || std::memcmp(magic, "FSR1", 4) != 0 || count > 16) {
            std::fprintf(stderr, "[gt3] no %s: %s keeps its NFS model car's sound\n", path.c_str(), c.name);
            return false;
        }
        std::vector<FsrLoop> loops(count);
        for (FsrLoop &l : loops) {
            std::uint32_t n = 0;
            f.read(reinterpret_cast<char *>(&l.side), 4), f.read(reinterpret_cast<char *>(l.edit), 16), f.read(reinterpret_cast<char *>(&l.rpm_a), 4);
            f.read(reinterpret_cast<char *>(&l.hz_a), 4), f.read(reinterpret_cast<char *>(&l.rpm_b), 4), f.read(reinterpret_cast<char *>(&l.hz_b), 4);
            f.read(reinterpret_cast<char *>(&l.volume), 4), f.read(reinterpret_cast<char *>(&n), 4);
            if (!f || n < 2 || n > 1u << 22) return false;
            std::vector<std::int16_t> s(n);
            f.read(reinterpret_cast<char *>(s.data()), static_cast<std::streamsize>(n) * 2);
            for (std::int16_t v : s) l.pcm.push_back(static_cast<float>(v) / 32768.0f);
        }
        f.read(reinterpret_cast<char *>(&g_fsr_higher), 4), f.read(reinterpret_cast<char *>(&g_fsr_from), 4), f.read(reinterpret_cast<char *>(&g_fsr_redline), 4);
        if (!f) return false;
        g_fsr = std::move(loops);
        state = 1;
        native::mixer::add_client(mix_fsr);
        std::fprintf(stderr, "[gt3] %s's engine sound: %zu loops from %s\n", c.name, g_fsr.size(), path.c_str());
        return true;
    }
    return false;
}

void hook_mixer() {
    static bool hooked = false;
    if (!hooked) hooked = true, native::mixer::add_client(mix);  // (the port's one mixer: carsound/mixer.hpp)
}

bool ensure_loaded(int car) {
    if (car < 0) return false;
    if (g_state[car]) return g_state[car] > 0;
    const SoundCar &c = kSoundCars[car];
    // Gran Turismo 4 Spec II's bank of the car first (kSpecIICars), when the mod's files are there
    if (const SpecIICar *m = specii_car(c.type)) {
        static const auto env = [](const char *name, float dflt) { const char *e = std::getenv(name); return e ? static_cast<float>(std::atof(e)) : dflt; };
        static const float trim = env("NFS_GT_SPECII_VOLUME", 0.63f), share = std::clamp(env("NFS_GT_SPECII_XFADE", 0.5f), 0.01f, 1.0f);
        const std::string dir = specii_dir();
        Bank engine, exhaust;
        if (load(dir + "/engine/" + m->bank, engine) && load(dir + "/exh" + std::to_string(m->grade) + "/" + m->bank, exhaust)) {
            // the loudest of them held to the loudest set the game had (the level of a set: the mean over its recordings of
            // RMS x volume; a car's: engine + 3 x exhaust, the chase camera's gains - 0.73 .. 1.47 over the banks used until
            // now, the NSX-R and the Viper at the top; the mod's SL 55 / E 55 / RX-7 / ZR-1 / RS 6 sets come to 1.75 .. 2.21
            // after the trim, +5 dB): NFS_GT_SPECII_CEILING (1.47; 0: none)
            static const float ceiling = env("NFS_GT_SPECII_CEILING", 1.47f);
            const auto level = [](const Bank &b) {
                double sum = 0;
                for (const Layer &l : b.layers) {
                    double sq = 0;
                    for (float v : l.pcm) sq += static_cast<double>(v) * static_cast<double>(v);
                    sum += std::sqrt(sq / static_cast<double>(std::max<std::size_t>(1, l.pcm.size()))) * static_cast<double>(l.volume);
                }
                return static_cast<float>(sum / static_cast<double>(std::max<std::size_t>(1, b.layers.size())));
            };
            const float total = (level(engine) + 3.0f * level(exhaust)) * trim;
            const float held = ceiling > 0 && total > ceiling ? ceiling / total : 1.0f;
            engine.trim = exhaust.trim = trim * held, engine.xfade = exhaust.xfade = share;
            if (held < 1.0f) std::fprintf(stderr, "[gt3] %s: Spec II's set at level %.2f held to %.2f (x %.2f)\n", c.name, static_cast<double>(total), static_cast<double>(ceiling), static_cast<double>(held));
            g_banks[car][0] = std::move(engine), g_banks[car][1] = std::move(exhaust);
            g_state[car] = 1;
            hook_mixer();
            std::fprintf(stderr, "[gt3] %s's engine sound: Gran Turismo 4 Spec II's bank %s (engine %zu layers, exh%d %zu layers) from %s\n", c.name,
                         m->bank, g_banks[car][0].layers.size(), m->grade, g_banks[car][1].layers.size(), dir.c_str());
            return true;
        }
        static bool said = false;
        if (!said) said = true, std::fprintf(stderr, "[gt3] no Spec II banks in %s (engine/%s): the GT banks as before\n", dir.c_str(), m->bank);
    }
    if (c.type == 68) return g_state[car] = -1, false;  // (the Zonda: Spec II's bank or the F50's NFS sound)
    const std::string dir = sound_dir(c), bank = c.bank;
    const bool ok = load(dir + "/engine/" + bank, g_banks[car][0]) && load(dir + "/" + c.exhaust + "/" + bank, g_banks[car][1]);
    g_state[car] = ok ? 1 : -1;
    if (ok) {
        hook_mixer();
        std::fprintf(stderr, "[gt3] %s's engine sound from %s: engine %zu layers, exhaust %zu layers\n", c.name, dir.c_str(),
                     g_banks[car][0].layers.size(), g_banks[car][1].layers.size());
    } else {
        std::fprintf(stderr, "[gt3] no GT engine banks in %s (engine/%s, %s/%s): car %d keeps its NFS model car's sound\n", dir.c_str(), c.bank,
                     c.exhaust, c.bank, c.type);
    }
    return ok;
}

float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }

}  // namespace

bool replaces_engine_sound(std::int32_t type) { return on() && (fsr_loaded(type) || ensure_loaded(sound_car(type))); }

void frame() {
    if (!on()) return;
    static float e_level = 0, x_level = 0;
    static std::uint32_t last_world = 0;
    static int still = 0;
    bool playing = false;
    float rpm = 0, t = 0;
    // on track as the game's flow has it (GAMEFLOW_STATE_RACING 6: the fly-by and pre-race too), not InGameFlag (the
    // lead, 2026-11-10: "the idle only starts once I move the car": nothing before the race was under way)
    static int last_rc = -1, last_on = -1;
    if (ps2::ld32(game::CurrentGameFlowState) == 6) {
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
        const std::uint32_t info = car ? ps2::ld32(car + 0xCu) : 0;
        const std::int32_t type = info ? static_cast<std::int32_t>(ps2::ld32(info + 0x534u)) : -1;
        const int sc = sound_car(type);
        const bool fsr = fsr_loaded(type);
        g_fsr_on.store(fsr, std::memory_order_release);
        if (fsr || (sc >= 0 && ensure_loaded(sc))) {
            g_current.store(fsr ? -1 : sc, std::memory_order_relaxed);
            rpm = ldf(car + 0x40u + 0x390u), t = std::clamp(ldf(car + 0x40u + 0x38Cu), 0.0f, 1.0f);
            // never under the car's idle (EngineInfo +0x2B0 IdleRPM, 950): the game's RPM is 0 standing still and right
            // after a pause, and the recordings at 200 rpm were too deep to hear (the lead, 2026-11-10: "no idle engine
            // sound", "after resuming the engine was silent for a few seconds")
            const float idle = ldf(info + 0x2B0u);
            if (!std::isfinite(rpm) || rpm < idle) rpm = std::isfinite(idle) && idle > 0 ? idle : 950.0f;
            // paused as the game decides it (IsGameFlowPaused 0x001680B8: *(int *)pRaceCoordinator == 6), not by the world's
            // clock standing still (it also stands at other times)
            const std::uint32_t coordinator = ps2::ld32(game::pRaceCoordinator);
            const bool paused = coordinator && ps2::ld32(coordinator) == 6;
            const std::uint32_t world = ps2::ld32(game::WorldTimeFrames);
            still = world == last_world ? still + 1 : 0;
            last_world = world;
            playing = !paused;
            const int rc = coordinator ? static_cast<int>(ps2::ld32(coordinator)) : -1;
            if (rc != last_rc || (playing ? 1 : 0) != last_on)  // the race stage (RCState: 1 fly-by, 2 pre-race, 3 racing, 6 paused)
                std::fprintf(stderr, "[gt3] engine sound %s (race stage %d, InGameFlag %u, rpm %.0f)\n", playing ? "on" : "off", rc,
                             ps2::ld32(game::InGameFlag), static_cast<double>(rpm));
            last_rc = rc, last_on = playing ? 1 : 0;
            static const bool log = std::getenv("NFS_GT3_SOUND_LOG") != nullptr;  // debugging: twice a second
            static std::uint64_t n = 0;
            if (log && n++ % 30 == 0)
                std::fprintf(stderr, "[gt3sound] rpm %.0f (game %.0f) throttle %.2f paused %d world still %d levels engine %.2f exhaust %.2f\n",
                             static_cast<double>(rpm), static_cast<double>(ldf(car + 0x40u + 0x390u)), static_cast<double>(t), paused ? 1 : 0, still,
                             static_cast<double>(e_level), static_cast<double>(x_level));
        }
    }
    // NFS's own engine sound mixing (PlayerEngineSound, the lead 2026-11-10: "on deceleration the sound feels like it
    // doesn't exist ... especially that ducker"):
    //   - RampThrottle: the throttle the sound uses goes half the way up to the pedal a frame, but only 1/8 of the way down,
    //     so a lift fades the drive sound over ~0.5 s instead of cutting it;
    //   - NFS crossfades to an off-throttle recording set of about the same loudness; GT3 has none, and its exhaust fell to
    //     a quarter on a lift (~9 dB at 6000 rpm): the exhaust keeps NFS_GT3_COAST_EXHAUST (0.6) of its full-throttle level
    //     with the throttle shut, the engine bank NFS_GT3_COAST_ENGINE (1.2) x its coasting level;
    //   - UpdateEngineDucker: after 5 s with the throttle at half or more, the engine eases to 0.75 of its level; back to 1
    //     as soon as the throttle drops under half.
    static const auto env = [](const char *name, float dflt) { const char *e = std::getenv(name); return e ? static_cast<float>(std::atof(e)) : dflt; };
    static const float coast_x = env("NFS_GT3_COAST_EXHAUST", 0.6f), coast_e = env("NFS_GT3_COAST_ENGINE", 1.2f);
    static float ramp = 0, duck_time = 0, duck = 1;
    // the gear shift (NFS UpdateGearShiftEffect: on an upshift the engine's volume dips while the gear changes, smoothed
    // back): CarState CurrentGear (Car +0x40 +0x388; 0 reverse, 1 neutral, 2 first ...) going up from first or higher: the
    // sound dips to NFS_GT3_SHIFT_DIP (0.45) for 0.15 s and comes back over ~0.2 s
    static std::int32_t last_gear = -1;
    static int dip_frames = 0;
    static float shift = 1;
    {
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
        const std::int32_t gear = playing && car ? static_cast<std::int32_t>(ps2::ld32(car + 0x40u + 0x388u)) : -1;
        static const float dip = env("NFS_GT3_SHIFT_DIP", 0.45f);
        if (gear >= 3 && last_gear >= 2 && gear > last_gear) dip_frames = 9;
        last_gear = gear;
        shift += ((dip_frames > 0 ? dip : 1.0f) - shift) * (dip_frames > 0 ? 0.5f : 0.15f);
        if (dip_frames > 0) --dip_frames;
    }
    ramp += (t - ramp) * (t > ramp ? 0.5f : 0.125f);
    if (ramp < 0.03f) ramp = 0;
    const float tr = playing ? ramp : 0.0f;
    if (playing && t >= 0.5f) {
        duck_time += 1.0f / 60.0f;
        if (duck_time > 5.0f) duck += (0.75f - duck) * 0.02f;
    } else {
        duck_time = 0, duck += (1.0f - duck) * 0.05f;
    }
    // GT3's bank levels (every frame toward the target, halfway), then level / 64 x the camera's gain (chase: 1.0 / 3.0)
    const float x_target = std::min(127.0f, 4.0f * (coast_x + (1.0f - coast_x) * tr) * 32.0f * 0.13f);
    const float e_target = std::min(127.0f, (std::fabs(tr - 0.375f) + 0.375f) * (1.0f + (coast_e - 1.0f) * (1.0f - tr)) * 127.0f * 0.13f);
    x_level = (x_level + (playing ? x_target : 0.0f)) * 0.5f, e_level = (e_level + (playing ? e_target : 0.0f)) * 0.5f;
    // where it is heard from (the lead, 2026-11-10: "in replay the sound doesn't change in loudness, no Doppler"): the player
    // view's camera (eViews[1] +0x38 pCamera, CurrentKey.Position +0x40) against the car (+0x470): GT3's overall gain
    // min(1, 32 / d) (GT3-revisited sound.md; 1 at the chase / bumper cameras, so racing sounds as before) and the Doppler
    // pitch c / (c + the speed it moves away, from the distance's change per frame, at most 80 m/s; a camera cut, over 10 m
    // in a frame, ignored), c 343 m/s
    static float last_d = -1, v_away = 0;
    float distance_gain = 1;
    {
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
        const std::uint32_t cam = ps2::ld32(game::eViews + 0x80u + 0x38u);
        if (playing && car && cam) {
            const float dx = ldf(cam + 0x40u) - ldf(car + 0x470u), dy = ldf(cam + 0x44u) - ldf(car + 0x474u), dz = ldf(cam + 0x48u) - ldf(car + 0x478u);
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (std::isfinite(d)) {
                distance_gain = std::min(1.0f, 32.0f / std::max(d, 0.25f));
                if (last_d >= 0 && std::fabs(d - last_d) < 10.0f) v_away += (std::clamp((d - last_d) * 60.0f, -80.0f, 80.0f) - v_away) * 0.2f;
                last_d = d;
            }
        } else {
            last_d = -1, v_away = 0;
        }
    }
    g_pitch.store(343.0f / (343.0f + v_away), std::memory_order_relaxed);
    g_rpm.store(rpm, std::memory_order_relaxed);
    g_engine_gain.store(e_level / 64.0f * 1.0f * distance_gain * duck * shift, std::memory_order_relaxed);
    g_exhaust_gain.store(x_level / 64.0f * 3.0f * distance_gain * duck * shift, std::memory_order_relaxed);
    // (the GT90) its loops carry their own on / off throttle levels: a steady level, the throttle only blends them. 0.55: about the GT sets' loudness on full throttle
    g_fsr_gain.store(0.55f * distance_gain * duck * shift, std::memory_order_relaxed);
    g_fsr_load.store(tr, std::memory_order_relaxed);
    g_playing.store(playing, std::memory_order_relaxed);
}

}  // namespace native::gt3_engine
