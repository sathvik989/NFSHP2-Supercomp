// The render window (NATIVE_PORT.md). MainLoop runs the simulation (input, the race coordinator, PrepareRealTimestep,
// World::DoTimestep), then menus, cameras and sound, then eDisplayFrame (all of the game's rendering), then
// ServiceResourceLoading. Between eDisplayFrame's entry and ServiceResourceLoading's, only rendering runs: there the
// VU0 arithmetic uses the PC's float add / multiply (ps2::fp::g_relaxed, fpu_simd.hpp) instead of the PS2-exact
// software rounding, several times faster; values the PS2 holds and a PC cannot (exponent 255) still take the exact
// path. Gameplay is untouched (scripts/gameplay_check.sh). NFS_RELAXED_RENDER=0 keeps the render code exact.

#include "../color_bake.hpp"
#include "../release_build.hpp"
#include "../studio.hpp"
#include "../studio_cam.hpp"
#include "port/render_window.hpp"
#include "players.hpp"

#include "scene_snapshot.hpp"

#include "ps2/os.hpp"
#include "ps2/fpu.hpp"  // (ps2::fp::g_relaxed: fpu_simd.hpp brings it only with AVX2 - GitHub issue 1, a PC without it)
#include "ps2/fpu_simd.hpp"
#include "ps2/gpu_access.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../debug_mode.hpp"
#include "../game/game.hpp"
#include "../guest_types.hpp"
#include "../barriers.hpp"
#include "../compose.hpp"
#include "../gpu_renderer.hpp"
#include "../modern_mode.hpp"
#include "../trigger_controls.hpp"
#include "../tuning_panel.hpp"
#include "../car_changer.hpp"
#include "../sim_handling.hpp"
#include "../track_editor.hpp"
#include "../photo_mode.hpp"
#include "widescreen.hpp"
#include "../audio/mp3_player.hpp"

namespace native::port {

void prefetch_sections();  // section_prefetch.cpp (H33)

namespace {

bool enabled() {
    static const bool on = [] { const char *v = std::getenv("NFS_RELAXED_RENDER"); return !(v && *v == '0'); }();
    return on;
}

// The release locks itself to 30 fps: LockTo30FPS (sdata) = 1, and eDisplayFrame then waits for a second vsync each
// frame (the world steps by the real time elapsed, 1/30 s). Original keeps the game's value (exact to a PS2); Modern mode
// runs it at 60 (0), and back in Original the game's own value returns. The beta ships 0: nothing to do there (H58).
void apply_frame_rate() {
    static std::uint32_t game_value = ~0u;  // the game's own value, once Modern mode changed it
    const std::uint32_t now = guest::rd<std::uint32_t>(game::LockTo30FPS);
    // (H143) NFS_LOOP_HZ=30: Modern keeps the release's lock - the game's whole loop 30 times a second with its own
    // 1/30 s step, exactly the release's; the pictures between come from the presenter (NFS_BLEND=1: each tick's draw
    // list drawn again at the moments between two ticks). Not with NFS_TICK_HZ=120 (the loop itself at 120).
    static const bool keep_lock = [] {
        const char *v = std::getenv("NFS_LOOP_HZ");
        const bool on = v && std::strcmp(v, "30") == 0;
        if (on) std::fprintf(stderr, "[modern] NFS_LOOP_HZ=30: the release's 30 fps lock kept in Modern mode (the game's loop at 30)\n");
        return on;
    }();
    if (native::modern_mode::on() && keep_lock) {
        if (now == 0) ps2::st32(game::LockTo30FPS, 1);  // (a state saved in Modern at 60 holds 0: the release's own value is 1)
        return;
    }
    if (native::modern_mode::on()) {
        if (now == 0) return;
        if (game_value == ~0u) {
            game_value = now;
            std::fprintf(stderr, "[modern] the release's 30 fps lock off (LockTo30FPS %u -> 0): 60 fps\n", now);
        }
        ps2::st32(game::LockTo30FPS, 0);
    } else if (game_value != ~0u && now != game_value) {
        ps2::st32(game::LockTo30FPS, game_value);
    }
}

bool service_resource_loading(ps2::Cpu &c) {
    native::debug_mode::service_tick(c);  // NFS_DEBUG=1: the number keys' commands (H45)
    set_wide_cull();  // (widescreen.cpp: the culling as wide as the picture)
    {
        // in a race: a player with a car (Player::pPlayersByIndex[0] 0x327778, Player::MyCar +4); the D-pad commands only then
        const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
        // (2026-12-24, the keyboard's race layout) driving: in a race, not paused (pPauseMenu State +0: ePAUSE_NOT_PAUSED = 0, as
        // joysticks.cpp reads it)
        // (the lead, 2026-12-26: "the arrow keys or wasd dont work on the pause menu" - a LAN race's pause menu: the race coordinator in its pause
        // state 6, the menu's own State not set; the arrows were the race's keys and the D-pad's commands, "Screenshot...") paused by either
        const std::uint32_t pause = guest::rd<std::uint32_t>(game::pPauseMenu), coordinator = guest::rd<std::uint32_t>(game::pRaceCoordinator);
        // (2026-12-27, GitHub issue 2: "after the race, when trying to move to exit race, buttons doesn't work and one of the buttons pressed
        // select button (which forced me to restart)" - a keyboard player: the menu after the finish is RCSTATE_POSTRACE 7, and the race
        // layout stayed on there: Up = gas = cross, which chose the highlighted Restart) the post-race menu as a menu too
        const std::uint32_t rc_state = coordinator ? guest::rd<std::uint32_t>(coordinator) : 0u;
        const bool paused = (pause && guest::rd<std::uint32_t>(pause) != 0u) || rc_state == 6u || rc_state == 7u;
        ps2::set_in_race(player && guest::rd<std::uint32_t>(player + 4) && !paused);  // (the D-pad's commands: not in a pause menu either)
        ps2::set_driving(player && guest::rd<std::uint32_t>(player + 4) && !paused);
        ps2::set_race_menu(player && guest::rd<std::uint32_t>(player + 4) && paused);  // (Enter chooses there, not resumes too)
        native::modern_mode::auto_debug_handling(c, player && guest::rd<std::uint32_t>(player + 4));  // NFS_DEBUG_HANDLING=1
        // NFS_CAR_LOD=force (Modern mode, in a race; OFF by default; the models alone, with the race unchanged: gt3_body.cpp
        // lod_a_models, the default): every car at its LOD A, body and tyres (the lead,
        // 2026-12-14: "remove the native car's LOD, that way we just have one car model per car to trace and not bounce
        // back and forth"). The game's own knobs: ForceCarLOD / ForceTireLOD (LODIndex, LOD_A 0, LOD_OFF -1 = no force),
        // read only by CarRenderInfo::Render (else by the car's size on the screen, CarBodyLodSwapSize); the front end's
        // RenderFrontEndCar saves, sets and puts them back itself. NOT THE DEFAULT: THE RACE GOES ANOTHER WAY with it (the
        // day stress drive's replay ended at -1352.04 -341.51, not -1362.89 -349.77, twice the same; without it where
        // the drive did), and it costs the game thread 13.9 -> 15.0 ms and the render thread 12.4 -> 15.1 ms at the
        // worst 0.1 % (the GPU the same). Never in Original: the whole-memory oracle sees the two words.
        static const bool lod_a = [] { const char *v = std::getenv("NFS_CAR_LOD"); return v && *v == 'f'; }();
        static bool forced = false;
        if (lod_a && native::modern_mode::on() && player && guest::rd<std::uint32_t>(player + 4)) {
            if (!forced) std::fprintf(stderr, "[modern] every car at LOD A in races (NFS_CAR_LOD=force: ForceCarLOD / ForceTireLOD 0 - the race plays differently with it)\n");
            ps2::st32(game::ForceCarLOD, 0), ps2::st32(game::ForceTireLOD, 0);
            forced = true;
        } else if (forced) {
            ps2::st32(game::ForceCarLOD, 0xFFFFFFFFu), ps2::st32(game::ForceTireLOD, 0xFFFFFFFFu);
            forced = false;
        }
    }
    native::track_editor::tick(c);  // F4 (Modern mode): the in-game track editor's edit mode
    native::studio_cam::tick(c);    // (H159) the main menu's STUDIO race: its free camera
    native::photo_mode::tick(c);  // (H119) photo mode (the pause menu's PHOTO MODE, F3) and the debug free cam (F10)
    const std::uint32_t keys = ps2::modern_keys_take();
    (void)(keys & 1u);  // (D-pad down was Debug handling's switch: cut for the release, RELEASE_CUTS.md A3 - now the MP3 player's)
    native::mp3_player::tick(c);  // the MP3 player (audio/mp3_player.cpp): D-pad down the next song, held the other music
    if (keys & 2u) native::cycle_fog();                         // F6: native fog -> the game's own -> off
    if (keys & 4u) native::barriers::reload_track_file();       // F7 (H78): the track editor's file read again
    native::studio::tick();                                     // (H159) tuning/studio/<track>_<time>.txt saved: the studio's knobs, live
    native::color_bake::tick();                                 // (H157) tuning/color_bake.txt saved: the baked colours' corrections, live
    if ((keys & 8u) && !native::release_build()) native::color_bake::toggle();  // Select: the baked colours / EA's, live (H157; the lead 2026-12-16: nothing else on it; cut 11: not in the release)
    {  // (H122, testing) NFS_SELECT_FLIP_EVERY=<frames>: ray tracing flipped by itself that often (Modern mode: headless flip checks; on Select until H157)
        static const int every = [] { const char *e = std::getenv("NFS_SELECT_FLIP_EVERY"); return e ? std::atoi(e) : 0; }();
        static int count = 0;
        if (every > 0 && native::modern_mode::on() && ++count % every == 0) native::rt_toggle_live();
    }
    native::modern_mode::apply_tuning();  // NFS_MODE=modern: the tuning file over the game's tables (H46)
    native::sim_handling::yaw_cap();      // Debug handling sim.max_yaw: the yaw rate cap (sim_handling.cpp)
    native::sim_handling::exit_drive();   // Debug handling sim.exit_grip: the exit grip boost after a long brake (sim_handling.cpp)
    native::tuning_panel::tick();
    native::car_changer::tick(c);         // Modern: the in-race car changer over the pause menu (L2; car_changer.cpp)         // Modern: the handling panel over the pause menu (L1; tuning_panel.cpp)
    native::trigger_controls::tick();     // Modern: the beta's L2 / R2 trigger configurations (trigger_controls.cpp)
    if constexpr (game::kRelease) apply_frame_rate();
    end_render_window();
    prefetch_sections();  // newly loaded track sections: their meshes / textures queued before their first draw
    native::scene::publish();  // the tick's draws are all in: its scene snapshot goes out
    return false;  // the game's own ServiceResourceLoading runs
}

// The vector units (VIF1 / VU1 and the GIF paths) run on the emulation thread, not on a thread of their own
// (PS2_NO_VU_THREAD, read by the host at start): with the thread, the window thread was left without work for ~40 ms
// about every third of a second in races, and the game waited for it (NATIVE_PORT.md, "Hitch hunt": the user's race,
// 61-84 frames over 20 ms per run; without it 2, and less CPU in all). Gameplay is the same either way
// (scripts/gameplay_check.sh). NFS_VU_THREAD=1 keeps the thread.
const bool g_vu_on_emulation_thread = [] {
    const char *v = std::getenv("NFS_VU_THREAD");
    if (!(v && *v == '1')) setenv("PS2_NO_VU_THREAD", "1", 0);
    return true;
}();

}

void begin_render_window() {
    if (enabled()) ps2::fp::g_relaxed = true;
}

void end_render_window() { ps2::fp::g_relaxed = false; }

namespace {
// g_relaxed is not in the machine state: a state saved inside the render window would go on relaxed in the run that saved
// it and exact in one that loads it (other render-side memory, a checkpoint that differs). Both end the window at the
// state, and the game's next eDisplayFrame opens it again (H20b).
const bool g_window_at_state = (ps2::on_state([](bool) { end_render_window(); }), true);
}

}

// The light flares' visibility test reads a 32 x 32 window of the Z buffer back from the GS every frame, at the sun's
// (or a lamp's) screen position, which moves a little each frame: each read missed the runtime's download cache and
// waited ~50 ms for the GS thread and the GPU (the load-in hitches). Its result only sets how bright a flare is drawn,
// so the latest read of the same window size is used at once (one frame old, a pixel or two off) and the exact one
// arrives for the next (ps2/gpu_access.hpp set_reuse_moved_downloads). NFS_EXACT_DOWNLOADS=1 turns this off.
// NFS_LATE_DOWNLOADS=1 (H20b): instead, every read gets the exact data of the previous read of the same window size (one
// read late) in every host mode, so a window run and a headless one give the game the same bytes (ps2/gpu_access.hpp
// set_late_downloads); NFS_EXACT_DOWNLOADS=1 still wins (exact reads, waited).
const bool g_reuse_moved_downloads = [] {
    const char *v = std::getenv("NFS_EXACT_DOWNLOADS");
    const char *late = std::getenv("NFS_LATE_DOWNLOADS");
    if (v && *v == '1') return true;
    if (late && *late == '1') ps2::gs::set_late_downloads(true);
    else ps2::gs::set_reuse_moved_downloads(true);
    return true;
}();

NFS_NATIVE(game::ServiceResourceLoading_hook, "ServiceResourceLoading", native::port::service_resource_loading);
