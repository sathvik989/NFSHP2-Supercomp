// Native audio S5 (NATIVE_AUDIO/core.md section 8): the surround output's C++ side - the setting, the device's channel
// count, and the game's own placement of its voices read once a frame. The panning, the decoder and the files are in Rust
// (native/rust_assets src/surround.rs, audio_layout.rs). Output only: nothing here writes the game, the IOP or the chip.
//
//   NFS_AUDIO_LAYOUT=<layout>                    the speakers: stereo (or unset: today's stereo, unchanged to the bit), 3.1,
//                                                3.1.2, 3.1.4, 5.1, 5.1.2, 5.1.4, 7.1, 7.1.2, 7.1.4, 9.1, 9.1.2, 9.1.4. 3.1 / 5.1 /
//                                                7.1 open the device so; the others ask for the whole 9.1.4 (14 channels, each
//                                                labelled) and are folded down to 7.1 when the device has no such speakers
//   NFS_AUDIO_SURROUND=objects|upmix             objects (default): the voices the game placed panned by their direction,
//                                                the rest through the "surround from stereo" decoder; upmix: all of it
//                                                through the decoder
//   NFS_AUDIO_SURROUND_DUMP=<dir>                every layout of the same batches: <dir>/stereo.wav (today's mix) and
//                                                <layout>.wav (WAVE_FORMAT_EXTENSIBLE); works muted and headless

#include "surround.hpp"

#include "native_audio.hpp"
#include "game/game.hpp"
#include "players.hpp"
#include "sound4.hpp"

#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(NFS_RUST_ASSETS_BUILT)
extern "C" {
std::uint32_t nfs_surround_configure(const char *layout, const char *mode, const char *dump);
void nfs_surround_voices(const std::uint16_t *azimuth, const std::uint8_t *placed, std::uint32_t count);
void nfs_surround_voice_place(std::uint32_t slot, bool on, float azimuth, float elevation);
void nfs_surround_voice_tag(std::uint32_t slot, std::uint8_t tag);
void nfs_surround_scene(std::uint8_t engine_tag, bool racing);
void nfs_surround_finish();
std::uint32_t nfs_surround_set_layout(const char *layout);
void nfs_surround_music_spread(bool on);
}
#endif

namespace native::audio {

namespace {

// bDriverPS2.c's m_aVoice[48] (SOUND_VOICE_INFO, 0x50 each), release 0x00321580 (beta 0x00318640): Type u16 at +0x04 (3 a
// stream channel, 1 / 2 a sample played by pan, 4 a sample played with an azimuth), Azimuth u16 at +0x1A (set by the play
// and by every SetChannelAzimuth; a stream's is made from its pan)
constexpr std::uint32_t kVoices = 0x00321580u, kVoiceSize = 0x50u, kVoiceCount = 48u;

bool g_on = false;

// ---- what each voice is and where (the lead's speaker rules, NATIVE_AUDIO_PLAN.md 2026-12-18) ----
// bVoiceMgr::Voices[48] release 0x00327C88 (beta 0x0031ED48; bVoice 8 bytes: m_VoiceId u16 = the chip voice, m_pSample +4)
// -> its bSample: m_Name char[32] +0x38 (release GetName 0x002735A8), m_Category u32 +0x84 (release SetCategory 0x00273618):
// 3 menu sounds, 6 speech (the cop speech stream, menu speech, radio noise, squelches: NATIVE_AUDIO/police_events.md 0, 6)
constexpr std::uint32_t kVoiceMgr = 0x00327C88u, kSampleName = 0x38u, kSampleCategory = 0x84u;
constexpr std::uint32_t kCameraPosition = 0x40u, kCameraDirection = 0x50u;  // Camera CurrentKey.Position / Direction
constexpr std::uint32_t kPlayerCar = 4u, kCarPosition = 0x60u;                // Player +4 the car; Car +0x60 State.Position
// the player's camera mode, as Player::GetGaugeMode (release 0x001795F8) reads it: Player +0xC8 pCameraMover (beta +0xC4),
// PlayerSettings.DriveCameraPOVIndex s8 +0x24; the mover's vtable +0x28, its GetPOV slot's function at +0x3C ==
// DriveCameraMover::GetPOV (release 0x0015C528) for the driving cameras; DriveCameraMover +0x74 pCameraInfo: NumFullScreenPOVs
// +0x0, NumSplitScreenPOVs +0x4, FullScreenPOVArray[4] +0x10 / SplitScreenPOVArray[4] +0x90 (POV 0x20, Type +0x0: POVTypes
// POV_BUMPER 0, POV_INCAR 1 (the hood), POV_OUTSIDE 2 (the chase cams, near and far))
constexpr std::uint32_t kPlayerMover = 0xC8u, kPlayerPov = 0x24u, kDriveGetPov = 0x0015C528u, kMoverInfo = 0x74u;

// surround.rs's tags
constexpr std::uint8_t kTagNone = 0, kTagCentre = 1, kTagImpact = 2, kTagPlayer = 3, kTagPlayerRear = 4, kTagLcr = 5, kTagMusic = 6;

// a sample's tag by its category and name: the centre takes all speech and the radio; menu and HUD sounds spread over
// L C R; the LFE the crashes, scrapes, bombs, tyre pops, landings, bumps and rim thumps (police_events.md 3, 5; cars.md 3.3)
std::uint8_t tag_of(const char *name, std::uint32_t category) {
    if (category == 6u) return kTagCentre;
    if (category == 3u) return kTagLcr;
    if (category == 4u || category == 5u) return kTagMusic;  // the jukebox's stream: racing / menu music (Music Surround)
    static const char *const hud[] = {"CountDownLow", "CountDownHigh", "FinishLine", "TimerCountdown", "ScorePoints", "RadarBeep"};
    for (const char *c : hud)
        if (std::strcmp(name, c) == 0) return kTagLcr;
    static const char *const impact[] = {"Crash", "Bomb", "TirePop", "BottomOut", "TireFlop", "MetalBump", "TireFlat"};
    for (const char *c : impact)
        if (std::strncmp(name, c, std::strlen(c)) == 0) return kTagImpact;
    return kTagNone;
}

float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }

// the player's POV type (0 bumper, 1 hood, 2 chase), -1 when it is not a driving camera (orbit, NIS, replay)
int pov_type(std::uint32_t player, bool split) {
    const std::uint32_t mover = ps2::ld32(player + kPlayerMover);
    if (!mover) return -1;
    const std::uint32_t vt = ps2::ld32(mover + 0x28u);
    if (!vt || ps2::ld32(vt + 0x3Cu) != kDriveGetPov) return -1;
    const std::uint32_t info = ps2::ld32(mover + kMoverInfo);
    const int index = static_cast<std::int8_t>(ps2::ld8(player + kPlayerPov));
    if (!info || index < 0 || index >= static_cast<int>(ps2::ld32(info + (split ? 4u : 0u)))) return -1;
    return static_cast<int>(ps2::ld32(info + (split ? 0x90u : 0x10u) + 0x20u * static_cast<std::uint32_t>(index)));
}

// the voices' tags and world places, once a frame (read-only): tags always; in a one-player race the cars and the
// helicopter placed for the lead's speaker zones (NATIVE_AUDIO_PLAN.md "The lead's speaker profiles"): the azimuth at the
// player's car's centre from the camera -> car line (0 ahead, right positive; in the hood / bumper cams, where the camera
// sits on the car, or whenever the camera is under 1.5 m from the car's centre or that line points backwards, the camera's
// own direction is the line), the elevation from the camera as before (the heights) and the player's own engine by the camera mode (chase:
// front L / R; hood and bumper: the back and the sides). Split screen keeps the game's own azimuth (each player's side).
void wire_voices() {
#if defined(NFS_RUST_ASSETS_BUILT)
    std::uint8_t tag[48] = {};
    for (std::uint32_t v = 0; v < 48; ++v) {
        const std::uint32_t id = ps2::ld16(kVoiceMgr + 8u * v), sample = ps2::ld32(kVoiceMgr + 8u * v + 4u);
        if (!sample || id >= 48) continue;
        char name[33] = {};
        for (std::uint32_t i = 0; i < 32; ++i) name[i] = static_cast<char>(ps2::ld8(sample + kSampleName + i));
        tag[id] = tag_of(name, ps2::ld32(sample + kSampleCategory));
    }
    // a stereo stream (the jukebox's) names only its first chip voice: the next one, a stream channel too (m_aVoice Type 3), is its right
    for (std::uint32_t v = 0; v + 1 < 48; ++v)
        if (tag[v] == kTagMusic && tag[v + 1] == kTagNone && ps2::ld16(kVoices + (v + 1) * kVoiceSize + 0x04u) == 3u) tag[++v] = kTagMusic;
    bool on[48] = {};
    bool racing = false;
    float az[48] = {}, el[48] = {};
    int pov = -1;
    if (ps2::ld32(game::InGameFlag) && ps2::ld32(game::CurrentGameFlowState) == 6) {
        racing = true;
        const int slots = native::players::moved() ? native::players::kMaxPlayers : 2;
        int players = 0;
        for (int n = 0; n < slots; ++n) players += ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n)) ? 1 : 0;
        native::audio::VoiceEmitter e[48];
        const std::uint32_t cam = native::sound4::player_camera(0), player = ps2::ld32(native::players::by_number());
        if (players == 1 && player && cam && native::audio::voice_emitters(e)) {
            pov = pov_type(player, false);
            float p[3], f[3], c[3];
            const std::uint32_t car = ps2::ld32(player + kPlayerCar);
            for (std::uint32_t i = 0; i < 3; ++i)
                p[i] = ldf(cam + kCameraPosition + 4u * i), f[i] = ldf(cam + kCameraDirection + 4u * i), c[i] = car ? ldf(car + kCarPosition + 4u * i) : p[i];
            // the line the angles are measured from: camera -> the car's centre (else the camera's direction)
            const float lx = c[0] - p[0], ly = c[1] - p[1], ll = std::sqrt(lx * lx + ly * ly);
            const bool by_car = car && ll >= 1.5f && lx * f[0] + ly * f[1] > 0.0f;
            const float ax = by_car ? lx : f[0], ay = by_car ? ly : f[1], fl = std::sqrt(ax * ax + ay * ay);
            const float *o = by_car ? c : p;  // where the angle is measured: the car's centre
            for (std::uint32_t v = 0; v < 48 && fl > 1e-6f; ++v) {
                if (!e[v].has) continue;
                if (e[v].owner == 0) {
                    // the player's own car: its engine by the camera mode; its tyres / horn keep the game's azimuth
                    if (e[v].engine && pov >= 0 && tag[v] == kTagNone) tag[v] = pov == 2 ? kTagPlayer : kTagPlayerRear;
                    continue;
                }
                const float dx = e[v].position[0] - o[0], dy = e[v].position[1] - o[1], d = std::sqrt(dx * dx + dy * dy);
                const float ex = e[v].position[0] - p[0], ey = e[v].position[1] - p[1], dz = e[v].position[2] - p[2];
                if (d < 1e-3f) continue;
                // the game's ComputeAzimuth's sense (on the ground, the right positive), not folded; up from the ground plane
                const float nx = dx / d, ny = dy / d, fx = ax / fl, fy = ay / fl;
                on[v] = true;
                az[v] = std::atan2(nx * fy - ny * fx, nx * fx + ny * fy) * (180.0f / 3.14159265f);
                // (the ceiling is the helicopter's, the tunnels' and the rain's: a car up a hill stays at ear height)
                el[v] = e[v].chopper ? std::atan2(dz, std::sqrt(ex * ex + ey * ey)) * (180.0f / 3.14159265f) : 0.0f;
            }
        }
    }
    for (std::uint32_t v = 0; v < 48; ++v) {
        nfs_surround_voice_tag(v, tag[v]);
        nfs_surround_voice_place(v, on[v], az[v], el[v]);
    }
    nfs_surround_scene(pov < 0 ? kTagNone : pov == 2 ? kTagPlayer : kTagPlayerRear, racing);
    // (the log: what was seen, once each - the wiring's proof in a run)
    static bool said[7] = {};
    static int said_pov = -2;
    static const char *const what[] = {"", "centre (speech / radio)", "impact (+ LFE)", "own engine, chase cam (front L / R)", "own engine, hood / bumper cam (back + sides)", "menu / HUD (L C R)", "music (the songs)"};
    for (std::uint32_t v = 0; v < 48; ++v)
        if (tag[v] && !said[tag[v]]) said[tag[v]] = true, std::fprintf(stderr, "[surround] first %s voice: chip voice %u\n", what[tag[v]], v);
    if (pov != said_pov && pov >= 0) said_pov = pov, std::fprintf(stderr, "[surround] player 1's camera: POV type %d (0 bumper, 1 hood, 2 chase)\n", pov);
#endif
}

const bool g_configured = [] {
#if defined(NFS_RUST_ASSETS_BUILT)
    const char *layout = std::getenv("NFS_AUDIO_LAYOUT"), *dump = std::getenv("NFS_AUDIO_SURROUND_DUMP");
    if (!(layout && *layout) && !(dump && *dump)) return false;  // today's stereo: nothing set up at all
    const char *mix = std::getenv("PS2_RUST_MIXER");
    if (mix && *mix == '0') {
        std::fprintf(stderr, "[surround] NFS_AUDIO_LAYOUT needs the Rust mixer (PS2_RUST_MIXER=0 set): stereo\n");
        return false;
    }
    const std::uint32_t device = nfs_surround_configure(layout, std::getenv("NFS_AUDIO_SURROUND"), dump);
    ps2::request_audio_channels(device);
    std::atexit(nfs_surround_finish);
    g_on = true;
    return true;
#else
    return false;
#endif
}();

}  // namespace

void set_layout(const char *layout) {
#if defined(NFS_RUST_ASSETS_BUILT)
    const char *mix = std::getenv("PS2_RUST_MIXER");
    if (mix && *mix == '0') return;
    ps2::request_audio_channels(nfs_surround_set_layout(layout));
    if (!g_on) std::atexit(nfs_surround_finish);
    g_on = true;
#else
    (void)layout;
#endif
}

void set_music_spread(bool on) {
#if defined(NFS_RUST_ASSETS_BUILT)
    nfs_surround_music_spread(on);
#else
    (void)on;
#endif
}

void surround_frame() {
    menu_frame();  // (audio_menu.cpp) the remembered layout at the start; the game's own mode leaving stereo
#if defined(NFS_RUST_ASSETS_BUILT)
    if (!g_on) return;
    std::uint16_t az[kVoiceCount];
    std::uint8_t placed[kVoiceCount];
    for (std::uint32_t v = 0; v < kVoiceCount; ++v) {
        const std::uint32_t at = kVoices + v * kVoiceSize;
        const std::uint16_t type = ps2::ld16(at + 0x04);
        az[v] = ps2::ld16(at + 0x1A);
        // placed in the world: played with an azimuth, or a sample given one since (a stream's azimuth is only its pan)
        placed[v] = type == 4 || ((type == 1 || type == 2) && az[v] != 0);
    }
    nfs_surround_voices(az, placed, kVoiceCount);
    wire_voices();
#endif
}

}  // namespace native::audio
