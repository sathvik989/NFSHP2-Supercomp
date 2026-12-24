// The game's simulation tick, fixed at one video field a frame (two under LockTo30FPS) (NATIVE_PORT.md, step 1b).
//
// MainLoop measures the time since the last frame and PrepareRealTimestep (0x001A0C50) quantises it into the
// world's timestep, in 1/3600 s (60 = one field), carrying the rounding error to the next frame. Under the recompiled
// runtime that "measured" time is emulated time, and whenever a frame's emulated cost runs a little over a field the
// step becomes 61-63: physics then depends on how long our code takes in emulated cycles. Here every frame is one
// field exactly, as on a PS2 that never drops a frame: the carried error is cleared and the game is handed one field
// of video time, so its own code quantises it to 60 (and records it for its Joylog as usual). A Joylog replay keeps its
// recorded steps. NFS_FIXED_TICK=0 turns this off.

#include "game/game.hpp"
#include "ghost.hpp"
#include "lan_stream.hpp"
#include "guest_types.hpp"
#include "blend.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "port/render_window.hpp"

#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <bit>
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <vector>

#include "ps2/tick_clock.hpp"

#include "ps2/system.hpp"

namespace {

constexpr std::uint32_t kVideoToReal = game::VideoToReal_literal;           // float: PrepareRealTimestep's video time -> real time factor
constexpr std::uint32_t kRealTimeElapsedError = game::RealTimeElapsedError;   // float
constexpr std::uint32_t kJoylogReplaying = game::Joylog_ReplayingFlag;         // Joylog::ReplayingFlag

unsigned g_hz = 60;  // the loops a second this loop was stepped for (prepare_real_timestep)

// ---- The simulation at its own rate under a faster loop (H141, the lead 2026-12-10: "decouple the physics back to the
// game's original" - then AI, traffic and cops too). At NFS_TICK_HZ=120 the WHOLE simulation (World::DoTimestep:
// physics, AI, traffic, cops, race logic, the world's clocks) runs as the PS2 release runs it: once every 1/30 s with
// the release's own step (120 units, as under its LockTo30FPS), and only the presentation runs every loop.
//   - The loops between: the game's own pause knob (TweakerPauseWorld -> World::IsWorldPaused): MainLoop then takes its
//     paused path - PrepareWorldTimestep(0), GenerateJoyEvents, no ReplayManager frame, no World::DoTimestep - while
//     menus, cameras, sound, the HUD and the drawing run as every loop. AdvanceWorldTime does nothing on a zero step,
//     so the world's clocks advance per sim step exactly as the release's.
//   - The sim loop: World::GetTimestep reads RealTimeElapsedQuantized (its only reader): 120 written at its entry.
//   - The pads are read at every vblank and their events made every loop: a sim step gets the newest reading.
//   - Shown between sim steps: each car's CarState pose (positions, body / wheel / brake matrices) blended between the
//     last two sim states and written into the car before the cameras and the drawing read it (UpdateCameraCoordinators'
//     entry); the true state is put back before the next sim step (World::DoTimestep's entry) - unless something
//     outside the sim changed the car meanwhile (a reset), then its bytes stay and the car starts unpaired.
//     A sim step's own state is on screen at the 4th loop after it (alpha 1/4, 2/4, 3/4, 1).
// NFS_SIM_HZ=loop: the sim every loop with the loop's step (the 1/120 s simulation built first, kept for comparison).
namespace sim {

// the sim step in the world's 1/3600 s units. The lead's decision (2026-12-10): 60 - every 2nd loop with a 1/60 s step,
// Modern's step at 60; NFS_SIM_HZ=30: 120 (every 4th loop, the release's 1/30 s step)
const std::int32_t kStepUnits = [] { const char *v = std::getenv("NFS_SIM_HZ"); return v && std::strcmp(v, "30") == 0 ? 120 : 60; }();
constexpr std::uint32_t kCarState = 0x40, kStateSize = 0x410;  // Car::State (CarState)
constexpr std::uint32_t kWorldCars = 28;  // World: the car count (World::DoTimestep's loops); the table +0x2C, or +0x1730 with Modern's raised limits
// CarState's pose: vectors blended linearly, matrices as rigid transforms
constexpr std::uint32_t kVectors[] = {0x10 /* GeometryPosition */, 0x20 /* Position */};
constexpr std::uint32_t kMatrices[] = {0x50 /* BodyMatrix */,  0xB0,  0xF0,  0x130, 0x170 /* WheelMatrix[4] */,
                                       0x1B0, 0x1F0, 0x230, 0x270 /* BrakeMatrix[4] */, 0x3C0 /* RelCoordMatrix */};

struct Track {
    std::uint32_t car = 0;
    std::array<std::uint8_t, kStateSize> previous{}, current{}, shown{};
    bool paired = false, wrote = false, seen = false;
};

void leave_cameras();     // (H143, below) the blended cameras' true keys back
bool g_on = false;        // this loop runs in the mode (prepare_real_timestep)
bool g_step = false;      // this loop is a sim loop
bool g_stepped = false;   // World::DoTimestep ran this loop: its states are taken at the presentation
std::int32_t g_time = kStepUnits - 30;  // units since the last sim step's time
float g_alpha = 1.0f;
std::uint32_t g_user_pause = 0;  // TweakerPauseWorld as the port's own users want it (the free camera, the editor)
std::vector<Track> g_tracks;
std::int32_t g_lost = 0;  // units of real time the sim did not take (a loop over a step long): the game behind real time
unsigned g_shown_blended = 0, g_put_back = 0, g_kept_foreign = 0, g_sim_steps = 0, g_loops = 0;  // NFS_TICK_LOG

bool wanted() {
    static const bool loop = [] { const char *v = std::getenv("NFS_SIM_HZ"); return v && std::strcmp(v, "loop") == 0; }();
    return !loop;
}

std::uint8_t *state_of(std::uint32_t car) { return ps2::g_ram + ((car + kCarState) & (ps2::kRamSize - 1)); }

bool pose_equal(const std::uint8_t *a, const std::uint8_t *b) {
    for (const std::uint32_t o : kVectors)
        if (std::memcmp(a + o, b + o, 12) != 0) return false;
    for (const std::uint32_t o : kMatrices)
        if (std::memcmp(a + o, b + o, 64) != 0) return false;
    return true;
}

void pose_copy(std::uint8_t *to, const std::uint8_t *from) {
    for (const std::uint32_t o : kVectors) std::memcpy(to + o, from + o, 12);
    for (const std::uint32_t o : kMatrices) std::memcpy(to + o, from + o, 64);
}

// before a sim step: every car back in the state the last step left it in
void put_back() {
    for (Track &t : g_tracks) {
        if (!t.wrote) continue;
        t.wrote = false;
        std::uint8_t *state = state_of(t.car);
        if (pose_equal(state, t.shown.data())) {
            pose_copy(state, t.current.data());
            ++g_put_back;
        } else {
            t.paired = false, t.car = 0;  // changed outside the sim (a reset, a teleport): its bytes stay
            ++g_kept_foreign;
        }
    }
}

// after the loop's sim part: the new states taken (a sim loop), then every paired car shown at alpha
void present() {
    const std::uint32_t world = guest::rd<std::uint32_t>(game::pCurrentWorld);
    if (!world) {
        g_tracks.clear();
        return;
    }
    if (g_stepped) {
        g_stepped = false;
        for (Track &t : g_tracks) t.seen = false;
        const std::int32_t count = guest::rd<std::int32_t>(world + kWorldCars);
        const std::uint32_t table = native::modern_memory::limits_on() ? 0x1730u : 0x2Cu;
        for (std::int32_t i = 0; i < count && i < 64; ++i) {
            const std::uint32_t car = guest::rd<std::uint32_t>(world + table + static_cast<std::uint32_t>(i) * 4u);
            if (!car) continue;
            Track *t = nullptr;
            for (Track &k : g_tracks)
                if (k.car == car) t = &k;
            const bool known = t != nullptr;
            if (!t) t = &g_tracks.emplace_back(), t->car = car;
            t->seen = true;
            t->previous = t->current;
            std::memcpy(t->current.data(), state_of(car), kStateSize);
            // paired: the same car a step ago, and not moved further than a car can in a step (a reset: 20 m = 2,160 km/h)
            float a[3], b[3];
            std::memcpy(a, t->previous.data() + 0x20, 12), std::memcpy(b, t->current.data() + 0x20, 12);
            const float d2 = (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]);
            t->paired = known && d2 < 400.0f;
        }
        std::erase_if(g_tracks, [](const Track &t) { return !t.seen; });
    }
    for (Track &t : g_tracks) {
        if (!t.paired || !t.car || g_alpha >= 1.0f) continue;  // (alpha 1: the car holds its true state already)
        std::uint8_t *state = state_of(t.car);
        if (t.wrote ? !pose_equal(state, t.shown.data()) : !pose_equal(state, t.current.data())) {  // changed outside the sim
            t.paired = false, t.wrote = false;
            ++g_kept_foreign;
            continue;
        }
        t.shown = t.current;
        for (const std::uint32_t o : kVectors) {
            float a[3], b[3], r[3];
            std::memcpy(a, t.previous.data() + o, 12), std::memcpy(b, t.current.data() + o, 12);
            for (int k = 0; k < 3; ++k) r[k] = a[k] + (b[k] - a[k]) * g_alpha;
            std::memcpy(t.shown.data() + o, r, 12);
        }
        for (const std::uint32_t o : kMatrices) {
            std::array<float, 16> a, b;
            std::memcpy(a.data(), t.previous.data() + o, 64), std::memcpy(b.data(), t.current.data() + o, 64);
            const std::array<float, 16> r = native::blend::rigid_blend(a, b, g_alpha);
            std::memcpy(t.shown.data() + o, r.data(), 64);
        }
        pose_copy(state, t.shown.data());
        t.wrote = true;
        ++g_shown_blended;
    }
    // at alpha 1 a car shown blended on the loops before shows its true state
    if (g_alpha >= 1.0f) put_back();
    // NFS_TICK_LOG=2: 48 loops of the first car, a while into the race (the time, the place between the steps, its x / y)
    static const bool trace = [] { const char *v = std::getenv("NFS_TICK_LOG"); return v && *v == '2'; }();
    static unsigned traced = 0;
    if (trace && !g_tracks.empty() && ++traced > 2400 && traced <= 2448) {
        const Track &t = g_tracks.front();
        float now[3], a[3], b[3];
        std::memcpy(now, state_of(t.car) + 0x20, 12), std::memcpy(a, t.previous.data() + 0x20, 12), std::memcpy(b, t.current.data() + 0x20, 12);
        std::fprintf(stderr, "[tick] loop %u: time %d step %d alpha %.2f paired %d wrote %d: x %.3f y %.3f (previous %.3f %.3f, current %.3f %.3f)\n",
                     traced, g_time, g_step, g_alpha, t.paired, t.wrote, now[0], now[1], a[0], a[1], b[0], b[1]);
    }
}

void write_pause() { ps2::st32(game::TweakerPauseWorld, g_user_pause ? g_user_pause : g_on && !g_step ? 1u : 0u); }

// each loop, from prepare_real_timestep: is this a sim loop, and where between the last two sim steps it is shown
void loop(bool on, float step_seconds) {
    const bool was = g_on;
    g_on = on;
    if (!on) {
        if (was) {
            put_back();
            leave_cameras();
            g_tracks.clear();
            g_time = kStepUnits - 30;
            write_pause();
        }
        return;
    }
    const std::int32_t units = std::max<std::int32_t>(1, static_cast<std::int32_t>(step_seconds * 3600.0f + 0.5f));
    g_time += units;
    g_step = g_time >= kStepUnits;
    // one sim step a loop at most (over 1/30 s a loop the world runs slow, as at 60); the time left over then is a
    // whole loop short of a step, so the pictures stay on the quarters between steps (capped at 119 they sat at
    // 0.49 / 0.74 / 0.99 / 1 for good after one long loop)
    if (g_step) {
        g_time -= kStepUnits;
        if (g_time > kStepUnits - 30) g_lost += g_time - (kStepUnits - 30), g_time = kStepUnits - 30;
    }
    g_alpha = std::min(1.0f, static_cast<float>(g_time + 30) / static_cast<float>(kStepUnits));
    write_pause();
    ++g_loops, g_sim_steps += g_step;
}

bool get_timestep(ps2::Cpu &) {
    if (g_on) ps2::st32(game::RealTimeElapsedQuantized, static_cast<std::uint32_t>(kStepUnits));
    return false;
}

bool do_timestep(ps2::Cpu &) {
    if (g_on) put_back(), g_stepped = true;
    return false;
}

// The presentation's time. The cameras (every mover's Update: the chase camera's eye / look splines), the camera
// shakers, sound::Update and the car sounds, the driver's animation and RenderCars step by WorldTimeElapsed - zero on the
// loops between sim steps and 1/30 s on a sim loop, so the camera moved 30 times a second under 120 pictures (the lead,
// 2026-12-10). From UpdateCameraCoordinators' entry to AdvanceWorldTime's they read the loop's own time instead
// (RealTimeElapsed), unless the world really stands (the game's pause, its pause timer, the port's own pause); the
// sim's value is back before the world's clocks advance by it.
std::uint32_t g_world_elapsed = 0;
bool g_world_elapsed_held = false;

void presentation_time() {
    const std::uint32_t coordinator = guest::rd<std::uint32_t>(game::pRaceCoordinator), world = guest::rd<std::uint32_t>(game::pCurrentWorld);
    if (!coordinator || !world || guest::rd<std::uint32_t>(coordinator) == 6u) return;  // (IsGameFlowPaused)
    if (g_user_pause || std::bit_cast<float>(guest::rd<std::uint32_t>(world + 380u)) > 0.0f) return;  // (World::IsWorldPaused)
    g_world_elapsed = guest::rd<std::uint32_t>(game::WorldTimeElapsed);
    g_world_elapsed_held = true;
    ps2::st32(game::WorldTimeElapsed, guest::rd<std::uint32_t>(game::RealTimeElapsed));
}

// NFS_TICK_LOG: after the picture is drawn, each car moving over 1 m/s - did the place the picture drew it at
// (CarState::GeometryPosition, what RenderCars hands CarRenderInfo::Render) change since the last picture?
unsigned g_drawn_moved = 0, g_drawn_still = 0;
void count_drawn() {
    static std::vector<std::pair<std::uint32_t, std::array<float, 3>>> last;
    std::vector<std::pair<std::uint32_t, std::array<float, 3>>> now;
    for (const Track &t : g_tracks) {
        if (!t.car) continue;
        std::array<float, 3> p, v;
        std::memcpy(p.data(), state_of(t.car) + 0x10, 12), std::memcpy(v.data(), t.current.data() + 0x30, 12);
        now.emplace_back(t.car, p);
        if (v[0] * v[0] + v[1] * v[1] + v[2] * v[2] < 1.0f) continue;
        for (const auto &l : last)
            if (l.first == t.car) ++(l.second == p ? g_drawn_still : g_drawn_moved);
    }
    last = std::move(now);
}

void sim_time() {
    if (g_on) count_drawn();
    if (!g_world_elapsed_held) return;
    g_world_elapsed_held = false;
    ps2::st32(game::WorldTimeElapsed, g_world_elapsed);
}

// ---- (H143) NFS_CAMERA=blend: the game's cameras at the sim's rate, blended for the pictures between.
// Measured (NATIVE_ENGINE_PLAN.md "H143", step 1): where the camera is reaches the simulation, so the game's own movers
// have to go on stepping with the sim whatever draws the picture. Here they step once a sim step - on the step's true
// car states and its own time, before the cars are shown blended, exactly the release's order (the sim, then the
// cameras on its result) - and a picture between two steps gets each view's Camera::CurrentKey blended between the last
// two with the cars' alpha: the eye, the target and the scalars linearly, the view matrix's rotation as a rotation with
// its translation made again from the blended eye (v3 = -(eye x R), Camera::SetCameraMatrix's relation). The true key
// is back before the movers step again (they read it: PreviousKey / VelocityKey). The world standing (a pause, the free
// camera, the editor): the movers step every loop as before.
constexpr std::uint32_t kCameraSize = 0x1D0u, kKeySize = 0x90u;  // Camera; CameraParams CurrentKey at +0
constexpr std::uint32_t kKeyPosition = 0x40u, kKeyDirection = 0x50u, kKeyTarget = 0x60u, kKeyFov = 0x84u;
constexpr std::uint32_t kKeyScalars[] = {0x70u /* TargetDistance */, 0x74u /* FocalDistance */, 0x78u /* DepthOfField */, 0x7Cu /* NearZ */, 0x80u /* FarZ */};
constexpr std::uint32_t kViewCamera = 0x38u, kViewMovers = 0x3Cu;  // eView::pCamera, CameraMoverList's head node

struct CameraTrack {
    std::uint32_t view = 0, camera = 0, mover = 0;
    std::array<std::uint8_t, kKeySize> previous{}, current{}, shown{};
    bool paired = false, wrote = false, seen = false;
};

const bool kCameraBlend = [] {
    const char *v = std::getenv("NFS_CAMERA");
    const bool on = v && std::strcmp(v, "blend") == 0;
    if (on) std::fprintf(stderr, "[tick] NFS_CAMERA=blend: with the sim at its own rate the game's cameras step with the sim, the pictures between blend the last two\n");
    return on;
}();
std::vector<CameraTrack> g_cameras;
bool g_world_runs = false;     // the last sim loop stepped the world (else: a pause - the movers step every loop)
bool g_camera_step = false;    // this loop the movers step (a sim loop whose world stepped)
std::uint32_t g_real_elapsed = 0;
unsigned g_camera_blended = 0, g_camera_cuts = 0;  // NFS_TICK_LOG

std::uint8_t *camera_at(std::uint32_t camera) { return ps2::g_ram + (camera & (ps2::kRamSize - 1)); }

void cameras_put_back() {
    for (CameraTrack &t : g_cameras) {
        if (!t.wrote) continue;
        t.wrote = false;
        std::uint8_t *key = camera_at(t.camera);
        if (std::memcmp(key, t.shown.data(), kKeySize) == 0) std::memcpy(key, t.current.data(), kKeySize);
        else t.paired = false;  // written meanwhile by someone else: its bytes stay
    }
}

void cameras_take(const std::uint32_t *views, int count) {
    for (CameraTrack &t : g_cameras) t.seen = false;
    for (int i = 0; i < count; ++i) {
        const std::uint32_t camera = guest::rd<std::uint32_t>(views[i] + kViewCamera), mover = guest::rd<std::uint32_t>(views[i] + kViewMovers);
        if (!camera) continue;
        CameraTrack *t = nullptr;
        for (CameraTrack &k : g_cameras)
            if (k.view == views[i]) t = &k;
        const bool known = t != nullptr && t->camera == camera && t->mover == mover;
        if (!t) t = &g_cameras.emplace_back(), t->view = views[i];
        t->camera = camera, t->mover = mover, t->seen = true, t->wrote = false;
        t->previous = t->current;
        std::memcpy(t->current.data(), camera_at(camera), kKeySize);
        // paired: the same mover on the same camera a step ago, and the eye not further than a cut (20 m)
        float a[3], b[3];
        std::memcpy(a, t->previous.data() + kKeyPosition, 12), std::memcpy(b, t->current.data() + kKeyPosition, 12);
        const float d2 = (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]);
        t->paired = known && d2 < 400.0f;
        if (known && !t->paired) ++g_camera_cuts;
    }
    std::erase_if(g_cameras, [](const CameraTrack &t) { return !t.seen; });
}

void cameras_show() {
    if (g_alpha >= 1.0f) {
        cameras_put_back();
        return;
    }
    for (CameraTrack &t : g_cameras) {
        if (!t.paired) continue;
        std::uint8_t *key = camera_at(t.camera);
        if (std::memcmp(key, t.wrote ? t.shown.data() : t.current.data(), kKeySize) != 0) {  // written by someone else
            t.paired = false, t.wrote = false;
            continue;
        }
        t.shown = t.current;
        const auto lerp3 = [&](std::uint32_t o, float *out) {
            float a[3], b[3];
            std::memcpy(a, t.previous.data() + o, 12), std::memcpy(b, t.current.data() + o, 12);
            for (int k = 0; k < 3; ++k) out[k] = a[k] + (b[k] - a[k]) * g_alpha;
            std::memcpy(t.shown.data() + o, out, 12);
        };
        float eye[3], scratch[3];
        lerp3(kKeyPosition, eye), lerp3(kKeyDirection, scratch), lerp3(kKeyTarget, scratch);
        for (const std::uint32_t o : kKeyScalars) {
            float a, b;
            std::memcpy(&a, t.previous.data() + o, 4), std::memcpy(&b, t.current.data() + o, 4);
            const float r = a + (b - a) * g_alpha;
            std::memcpy(t.shown.data() + o, &r, 4);
        }
        std::uint16_t fa, fb;
        std::memcpy(&fa, t.previous.data() + kKeyFov, 2), std::memcpy(&fb, t.current.data() + kKeyFov, 2);
        const std::uint16_t fov = static_cast<std::uint16_t>(fa + static_cast<std::int32_t>(std::lround(static_cast<float>(static_cast<std::int16_t>(fb - fa)) * g_alpha)));
        std::memcpy(t.shown.data() + kKeyFov, &fov, 2);
        std::array<float, 16> a, b;
        std::memcpy(a.data(), t.previous.data(), 64), std::memcpy(b.data(), t.current.data(), 64);
        std::array<float, 16> m = native::blend::rigid_blend(a, b, g_alpha);
        for (int i = 0; i < 3; ++i) m[12 + i] = -(eye[0] * m[i] + eye[1] * m[4 + i] + eye[2] * m[8 + i]);
        m[15] = b[15];
        std::memcpy(t.shown.data(), m.data(), 64);
        std::memcpy(key, t.shown.data(), kKeySize);
        t.wrote = true;
        ++g_camera_blended;
    }
}

void leave_cameras() {
    cameras_put_back();
    g_cameras.clear();
    g_world_runs = g_camera_step = false;
}

bool update_camera_coordinators(ps2::Cpu &c) {
    if (!g_on) return false;
    if (kCameraBlend) {
        if (g_step) g_world_runs = g_stepped;
        if (g_world_runs) {
            g_camera_step = g_stepped;
            if (!g_camera_step) return present(), presentation_time(), true;  // a picture between: no coordinator steps
            // the sim loop: the coordinators and the movers on the step's true states and its time; the cars are shown
            // blended after them (camera_blend)
            g_real_elapsed = guest::rd<std::uint32_t>(game::RealTimeElapsed);
            const std::uint32_t step = std::bit_cast<std::uint32_t>(static_cast<float>(kStepUnits) / 3600.0f);
            ps2::st32(game::RealTimeElapsed, step);
            c.f[12] = step;
            return false;
        }
        if (!g_cameras.empty()) cameras_put_back(), g_cameras.clear();
    }
    present(), presentation_time();
    return false;
}

}  // namespace sim

// The game's clocks at 120 loops a second (H141). AdvanceRealTime / AdvanceWorldTime add each loop's step to the clocks
// everything reads: RealTimer / WorldTimer in 1/4000 s ticks (Timer::SetTime: trunc(t * 4000 + 0.5) - the race clock,
// the split times, the AI's timers, the front end's animations) and RealTimeFrames / WorldTimeFrames in 1/60 s.
// Rounded PER LOOP: a 1/60 s loop adds 67 ticks (66.67: the clocks run 0.5 % fast, as the game always did at 60), a
// 1/120 s loop would add 33 (33.33: 1 % slow) - the same lap 1.5 % shorter on the race clock at 120 than at 60. And
// AdvanceRealTime adds at least ONE frame a loop (movn a1,v0,v0), so RealTimeFrames would run at twice its rate.
// So at 120 these two run here, the same statements with two changes: the ticks are 67 per 60 of the step's 1/3600 s
// units with the remainder carried (a 60-unit loop: 67, as the game's own), and RealTimeFrames adds what the time gives
// (0 or 1). At 60 (Original, the lock, Modern at 60) the game's own code runs: return false.
constexpr std::uint32_t kSixtieth = 0x3C888889u, kTickSeconds = 0x3983126Fu;  // the functions' literals: 1/60 f, 0.00025 f

std::int32_t clock_ticks(float seconds, std::int32_t &rest) {
    const std::int32_t units = static_cast<std::int32_t>(seconds * 3600.0f + 0.5f);
    rest += units * 67;
    const std::int32_t ticks = rest / 60;
    rest %= 60;
    return ticks;
}

bool advance_real_time(ps2::Cpu &) {
    native::ghost::after_picture();  // (a Free Run's ghost car, ghost.cpp: the picture is drawn)
    if (g_hz != 120u) return false;
    static std::int32_t rest = 0;
    const float elapsed = guest::rd<float>(game::RealTimeElapsed);
    const float frame = guest::rd<float>(game::RealTimeElapsedFrame) + elapsed;
    const std::int32_t frames = static_cast<std::int32_t>(frame * 60.0f);
    const std::uint32_t total = guest::rd<std::uint32_t>(game::RealTimeFrames) + static_cast<std::uint32_t>(frames);
    ps2::st32(game::RealTime, total);
    ps2::st32(game::RealTimeFrames, total);
    ps2::st32(game::RealTimeElapsedFrame, std::bit_cast<std::uint32_t>(frame - static_cast<float>(frames) * std::bit_cast<float>(kSixtieth)));
    ps2::st32(game::RealTimer, guest::rd<std::uint32_t>(game::RealTimer) + static_cast<std::uint32_t>(clock_ticks(elapsed, rest)));
    ps2::st32(game::RealLoopCounter, guest::rd<std::uint32_t>(game::RealLoopCounter) + 1u);
    return true;
}

bool advance_world_time(ps2::Cpu &) {
    sim::sim_time();
    if (g_hz != 120u || sim::g_on) return false;  // (the sim at its own rate: the release's step, the game's own code)
    static std::int32_t rest = 0;
    ps2::st32(game::NeedToPrepareWorldTimestep, 1u);
    const float elapsed = guest::rd<float>(game::WorldTimeElapsed);
    if (elapsed == 0.0f) return true;
    const float frame = guest::rd<float>(game::WorldTimeElapsedFrame) + elapsed;
    const std::int32_t frames = static_cast<std::int32_t>(frame * 60.0f);
    const std::uint32_t total = guest::rd<std::uint32_t>(game::WorldTimeFrames) + static_cast<std::uint32_t>(frames);
    ps2::st32(game::WorldTime, total);
    ps2::st32(game::WorldTimeFrames, total);
    ps2::st32(game::WorldTimeElapsedFrame, std::bit_cast<std::uint32_t>(frame - static_cast<float>(frames) * std::bit_cast<float>(kSixtieth)));
    const std::uint32_t timer = guest::rd<std::uint32_t>(game::WorldTimer) + static_cast<std::uint32_t>(clock_ticks(elapsed, rest));
    ps2::st32(game::WorldTimer, timer);
    ps2::st32(game::WorldLoopCounter, guest::rd<std::uint32_t>(game::WorldLoopCounter) + 1u);
    ps2::st32(game::WorldTimeElapsed, 0u);
    ps2::st32(game::WorldTimeSeconds, std::bit_cast<std::uint32_t>(static_cast<float>(static_cast<std::int32_t>(timer)) * std::bit_cast<float>(kTickSeconds)));
    return true;
}

bool prepare_real_timestep(ps2::Cpu &c) {
    native::port::end_render_window();  // the simulation's tick: never with relaxed arithmetic
    static const bool on = [] { const char *v = std::getenv("NFS_FIXED_TICK"); return !(v && *v == '0'); }();
    if (!on || guest::rd<std::int32_t>(kJoylogReplaying) != 0) return false;
    const float factor = std::bit_cast<float>(guest::rd<std::uint32_t>(kVideoToReal));
    if (!(factor > 0.0f)) return false;
    const std::uint32_t error = guest::rd<std::uint32_t>(kRealTimeElapsedError);
    ps2::st32(kRealTimeElapsedError, 0u);
    // a frame is one field, or two while the game's LockTo30FPS holds it to every second vsync (the release ships 1,
    // the beta 0; Modern mode clears it): one field there ran the release's world at half speed
    // (the release's eDisplayFrame waits only in a race: InGameFlag too, else its menus ran at twice the speed)
    const bool locked = guest::rd<std::uint32_t>(game::LockTo30FPS) != 0 &&
                        (!game::LockTo30FPS_NeedsInGame || guest::rd<std::uint32_t>(game::InGameFlag) != 0);
    // (H141) NFS_TICK_HZ=120 in Modern mode: the machine makes 120 fields a second (ps2::set_field_hz) and a loop is
    // 1/120 s - 30 of the world's 1/3600 s units. Original mode and the 30 fps lock: as before.
    static const unsigned asked = [] {
        const char *v = std::getenv("NFS_TICK_HZ");
        const long hz = v && *v ? std::strtol(v, nullptr, 10) : 60;
        if (hz != 60) std::fprintf(stderr, "[tick] NFS_TICK_HZ=%ld: %s\n", hz, hz == 120 ? "the game's loop 120 times a second in Modern mode (30 units a loop)" : "not 60 or 120, ignored");
        return hz == 120 ? 120u : 60u;
    }();
    // (H143, the lead's play test 2026-12-11: at 120 the FMVs played at twice the speed, the scrolling between cars and
    // tracks and the select screen's car spin too, the menus' timed animations at half) The front end is written per
    // MainLoop pass in many places: outside a race (InGameFlag 0: menus, movies, loading) the loop stays at 60, exactly
    // as Modern at 60; the race runs at 120. NFS_TICK_MENUS=120: the front end at 120 too (as before, to look at it).
    static const bool menus_fast = [] { const char *v = std::getenv("NFS_TICK_MENUS"); return v && std::strcmp(v, "120") == 0; }();
    const bool in_race = menus_fast || guest::rd<std::uint32_t>(game::InGameFlag) != 0;
    const unsigned hz = !locked && in_race && native::modern_mode::on() ? asked : 60u;
    g_hz = hz;
    ps2::set_field_hz(hz == 60u ? 0u : hz);
    // PrepareRealTimestep raises the step to at least 1/60 s (NTSC: max.s with the literal right after the 0.02 / 0.06 PAL
    // pair, VideoToReal_literal + 0xC in both builds - beta 0x3256D8, release 0x32E604; its only reader, mips_tools xref):
    // at 120 the floor is 1/120 s, or every loop stepped a whole field and the world ran at twice the speed
    // A loop that came late is a longer step (the real time between the clock's last two releases, ps2::tick_clock), not
    // a slower game: the GPU or the game thread over 8.3 ms a loop would run the world slow. Within 1.5 % of 1/120 s it is
    // 1/120 s exactly (30 units, no error carried); else the measured time, the game's own rounding and its carried
    // error, its cap 0.05 s; the floor one unit. NFS_TICK_STEP=fixed: always 1/120 s (a run that must repeat).
    static const bool follow = [] { const char *v = std::getenv("NFS_TICK_STEP"); return !(v && std::strcmp(v, "fixed") == 0); }();
    ps2::tick_clock::g_follow.store(hz == 120u && follow, std::memory_order_relaxed);
    float step = locked ? 2.0f / 60.0f : 1.0f / static_cast<float>(hz);
    float floor = 1.0f / 60.0f;
    // (H143, the lead's play test 2026-12-11: "main menu select animations run at half speed") The fields since the last
    // loop: the front end does not make a loop every field (measured in the menus at 4K: 600 loops in 13 - 17 s, 35 - 46
    // a second, each stepped 1/120 s - its time-driven animations ran at a third to a half of their speed). The clock's
    // measured time is between its last two releases - one field whatever the loop took - so a loop of several fields is
    // counted here and stepped fields / 120 s (the game's own cap, 0.05 s).
    static std::uint64_t last_field = 0;
    const std::uint64_t field = ps2::frame_count();
    const std::uint64_t fields = last_field && field > last_field ? field - last_field : 1;
    last_field = field;
    // (2026-12-22, the lead: "Yes, build it") Modern at 60, in a race: a loop that took 2 or 3 fields (4 players and 16 cars: ~19 loops a second) is
    // stepped by those fields, as the game's own PrepareRealTimestep steps by the video fields elapsed - not 1/60 s, which ran the race at a third of
    // real speed (SPLIT_SCREEN_PLAN.md "Step 1 measured"). Fields are the emulated machine's, so a run repeats. A loop on time (one field): 1/60 s exactly,
    // as before. More than 6 fields (a load, a hitch): one field. Not in LAN play (its machines step in lockstep) nor with NFS_LATE_STEP=0.
    static const bool late_step = [] { const char *v = std::getenv("NFS_LATE_STEP"); return !(v && *v == '0'); }();
    if (hz == 60u && !locked && in_race && late_step && native::modern_mode::on() && fields >= 2 && fields <= 6 && ps2::lan_players() == 0 && !ps2::net_on()) {
        step = static_cast<float>(std::min<std::uint64_t>(fields, 3)) / 60.0f;
        static unsigned long told = 0;
        if (told++ < 3) std::fprintf(stderr, "[tick] a loop of %llu fields at 60: stepped %.4f s (the game's own rule; NFS_LATE_STEP=0 off)\n", static_cast<unsigned long long>(fields), static_cast<double>(step));
    }
    // (2026-12-22, the LAN redesign) A streamed race: the step keeps this game's race time on the race clock (lan_stream.cpp race_step: the loop's
    // fields, a field more when behind, up to 1 % for the small rest); the game's own rounding with its carried error
    if (hz == 60u && !locked && in_race && native::modern_mode::on() && ps2::net_on())
        if (const float clocked = native::lan_stream::race_step(fields); clocked > 0.0f) {
            step = clocked, floor = 1.0f / 3600.0f;
            ps2::st32(kRealTimeElapsedError, error);
        }
    if (hz == 120u) {
        floor = step;
        const double measured = static_cast<double>(ps2::tick_clock::g_step_ns.load(std::memory_order_relaxed)) * 1e-9;
        if (fields >= 2) {
            step = static_cast<float>(std::min<std::uint64_t>(fields, 6)) / 120.0f;
        } else if (follow && measured > 0.0 && sim::wanted()) {
            // the sim at its own rate: a picture is shown on a refresh, so a loop's time is whole refreshes (a loop a
            // little late still makes the next refresh; the measured time between sim steps moved the cars unevenly
            // from picture to picture: 0.57 / 0.18 / 0.97 / 0.57 m at 245 km/h for 0.57 each)
            const double refreshes = std::clamp(std::floor(measured * 120.0 + 0.5), 1.0, 6.0);
            step = static_cast<float>(refreshes / 120.0);
        } else if (follow && measured > 0.0 && std::fabs(measured * 120.0 - 1.0) > 0.015) {
            step = static_cast<float>(std::min(measured, 0.05));
            floor = 1.0f / 3600.0f;
            ps2::st32(kRealTimeElapsedError, error);  // (the error carried across measured steps)
        }
    }
    ps2::st32(kVideoToReal + 0xC, std::bit_cast<std::uint32_t>(floor));
    // (H143, the same play test: "car select screen the cars spin 2x speed") SelectCar turns the car by
    // ChooseCarRotationSpeed (a bAngle, the game's own knob) every MainLoop pass: half of it at 120 passes a second.
    {
        static const std::int16_t original = guest::rd<std::int16_t>(game::ChooseCarRotationSpeed);
        // (by the fields this loop took: a loop of two fields turns it the game's own amount)
        const std::int16_t want = hz == 120u ? static_cast<std::int16_t>(original * static_cast<int>(std::min<std::uint64_t>(fields, 6)) / 2) : original;
        if (guest::rd<std::int16_t>(game::ChooseCarRotationSpeed) != want) ps2::st16(game::ChooseCarRotationSpeed, static_cast<std::uint16_t>(want));
        static bool told = false;
        if (hz == 120u && !told) told = true, std::fprintf(stderr, "[tick] ChooseCarRotationSpeed %d: %d a field at 120 loops a second\n", original, original / 2);
    }
    sim::loop(hz == 120u && sim::wanted(), step);
    // NFS_TICK_LOG=1: every 600 loops the clocks' advance over them (ticks of 1/4000 s, frames of 1/60 s) and the steps' sum
    static const bool log = [] { const char *v = std::getenv("NFS_TICK_LOG"); return v && *v == '1'; }();
    if (log) {
        static std::uint32_t loops = 0, world_timer = 0, real_timer = 0, world_frames = 0, real_frames = 0;
        static double steps = 0.0;
        steps += step;
        if (++loops == 600) {
            const std::uint32_t wt = guest::rd<std::uint32_t>(game::WorldTimer), rt = guest::rd<std::uint32_t>(game::RealTimer);
            const std::uint32_t wf = guest::rd<std::uint32_t>(game::WorldTimeFrames), rf = guest::rd<std::uint32_t>(game::RealTimeFrames);
            std::fprintf(stderr, "[tick] 600 loops at %u a second, steps %.4f s: WorldTimer +%d ticks (%.1f a second of step), RealTimer +%d (%.1f), WorldTimeFrames +%d (%.2f), RealTimeFrames +%d (%.2f)\n",
                         hz, steps, static_cast<int>(wt - world_timer), (wt - world_timer) / steps, static_cast<int>(rt - real_timer), (rt - real_timer) / steps,
                         static_cast<int>(wf - world_frames), (wf - world_frames) / steps, static_cast<int>(rf - real_frames), (rf - real_frames) / steps);
            loops = 0, steps = 0.0, world_timer = wt, real_timer = rt, world_frames = wf, real_frames = rf;
            if (sim::g_on)
                std::fprintf(stderr, "[tick] the sim at %d: %u sim steps in %u loops, %.3f s behind real time; %zu cars followed, %u poses shown blended, %u put back, %u changed outside the sim\n",
                             3600 / sim::kStepUnits, sim::g_sim_steps, sim::g_loops, sim::g_lost / 3600.0, sim::g_tracks.size(), sim::g_shown_blended, sim::g_put_back, sim::g_kept_foreign);
            sim::g_lost = 0;
            if (sim::g_on)
                std::fprintf(stderr, "[tick] moving cars drawn at a new place since the last picture: %u, at the same place: %u\n", sim::g_drawn_moved, sim::g_drawn_still);
            sim::g_drawn_moved = sim::g_drawn_still = 0;
            if (sim::g_on && sim::kCameraBlend)
                std::fprintf(stderr, "[tick] cameras: %zu followed, %u keys shown blended, %u cuts\n", sim::g_cameras.size(), sim::g_camera_blended, sim::g_camera_cuts);
            sim::g_camera_blended = sim::g_camera_cuts = 0;
            sim::g_sim_steps = sim::g_loops = sim::g_shown_blended = sim::g_put_back = sim::g_kept_foreign = 0;
        }
    }
    c.f[12] = std::bit_cast<std::uint32_t>(step / factor);  // $f12: video_time_elapsed
    return false;  // the game's own PrepareRealTimestep runs with it
}

}

NFS_NATIVE(game::PrepareRealTimestep_hook, "PrepareRealTimestep", prepare_real_timestep);
NFS_NATIVE(game::AdvanceRealTime_hook, "AdvanceRealTime", advance_real_time);
NFS_NATIVE(game::AdvanceWorldTime_hook, "AdvanceWorldTime", advance_world_time);
NFS_NATIVE(game::World_GetTimestep_hook, "World::GetTimestep", sim::get_timestep);
NFS_NATIVE(game::World_DoTimestep_hook, "World::DoTimestep", sim::do_timestep);
NFS_NATIVE(game::UpdateCameraCoordinators_hook, "UpdateCameraCoordinators", sim::update_camera_coordinators);

namespace native::port {
bool camera_blend(ps2::Cpu &c, const std::uint32_t *views, int count, void (*step)(ps2::Cpu &, std::uint32_t view)) {
    using namespace sim;
    if (!kCameraBlend || !g_on || !g_world_runs) return false;
    if (g_camera_step) {
        g_camera_step = false;
        cameras_put_back();
        for (int i = 0; i < count; ++i) step(c, views[i]);
        cameras_take(views, count);
        ps2::st32(game::RealTimeElapsed, g_real_elapsed);
        present(), presentation_time();
    }
    cameras_show();
    return true;
}

// TweakerPauseWorld for the port's own users (the free camera): the sim's pause between its steps shares the knob
void set_world_pause(std::uint32_t value) {
    sim::g_user_pause = value;
    sim::write_pause();
}
std::uint32_t world_pause() { return sim::g_user_pause; }
}  // namespace native::port
