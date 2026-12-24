// Emulated time pinned to the tick (H12, PRESENTER_DESIGN.md "Emulated time"). The cost of the game's own code (its
// rendering above all) reaches the game only where it polls emulated time; these switches make those polls see the
// same thing in every tick however long the code before them took, so render work can shrink or move off the game
// thread without changing the game. Measured with NFS_FRAME_STATE_LOG (port/gameplay_oracle.cpp): normal and
// NFS_DVS_PROBE=skip give the same log with both on.
//
//   NFS_SOUND_PER_TICK=1  sound::Update (0x001ACAA8) does its work on the first call of every game tick. The game's own
//                         gate runs it only when more than 8 ms of emulated ticks passed since it last did, so a short
//                         frame after one that ran over a vblank skipped it (H11: RedLineSyncRPM one frame stale). The
//                         PS2 at full speed always runs it. Further calls in the same tick keep the game's gate.
//   NFS_IO_PER_TICK=1     CD reads complete just before the vblank at or after their emulated completion
//                         (PS2_CD_AT_VBLANK, runtime/src/iop/kernel.cpp cd_completion_at), so the file system's polls
//                         (CheckForCDCompletion from ServiceResourceLoading / bServiceFileSystem, after eDisplayFrame)
//                         see a completion in the tick that starts at that vblank, wherever in the frame they run.
//
// Both only read / write timing state the game keeps for those gates; gameplay state is untouched. Both on by default
// (the lead's decision, 2026-11-02; the gameplay golden was re-recorded with them): =0 turns either off.

#include "port/port.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/os.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace native::port {

namespace {

constexpr std::uint32_t kSoundLastTick = game::sound_Update_nOldTick;    // sound::Update's static nOldTick_4725 (bGetTicker value)
constexpr std::uint32_t kTicksPerSecond = game::TicksPerSecond_literal;   // float, what bGetTickerDifference divides by (COP0 Count rate)
constexpr std::uint32_t kRealLoopCounter = game::RealLoopCounter;  // int RealLoopCounter: +1 per MainLoop pass (AdvanceRealTime)

bool switch_on(const char *name) {
    const char *v = std::getenv(name);
    return !(v && *v == '0');
}

// the tick sound::Update was last opened in: not in the machine state, so it starts again at every save and load (a state's
// recording and its replay alike: ps2::on_state)
std::int32_t g_forced_tick = -1;
const bool g_forced_tick_reset = (ps2::on_state([](bool) { g_forced_tick = -1; }), true);

bool sound_update(ps2::Cpu &c) {
    static const bool on = switch_on("NFS_SOUND_PER_TICK");
    if (!on) return false;
    std::int32_t &forced_tick = g_forced_tick;
    const std::int32_t tick = guest::rd<std::int32_t>(kRealLoopCounter);
    if (tick == forced_tick) return false;  // again in the same tick: the game's own gate
    forced_tick = tick;
    // the gate compares bGetTicker() (COP0 Count) with nOldTick: put nOldTick 20 ms back, so it passes
    const std::uint32_t now = ps2::mfc0(c, 9, 0);
    const float per_second = guest::rd<float>(kTicksPerSecond);
    const std::uint32_t back = per_second > 0 ? static_cast<std::uint32_t>(per_second * 0.020f) : 294912000u / 50u;
    ps2::st32(kSoundLastTick, now - back);
    return false;  // the game's sound::Update runs, its gate open
}

// NFS_IO_PER_TICK: the runtime reads PS2_CD_AT_VBLANK at the first CD read, after this. In Modern also PS2_CD_FROM_FIELD
// (NFS_READS_FROM_FIELD=0 off; the master 2026-12-15, the lead: "Yes, do it"): a read timed from the start of the field it
// was issued in, so the game's own work before it in that field - Modern's draw distance (x 3 only with RT off), the native
// drawing, a build's ported cycles - no longer moves a load to another frame and the race with it (NATIVE_RENDER_COUPLING.md
// "the draw distance, through load timing"). Original keeps the exact issue cycle (its oracles).
const bool g_io_per_tick = [] {
    if (switch_on("NFS_IO_PER_TICK")) {
        setenv("PS2_CD_AT_VBLANK", "1", 1);
        const char *mode = std::getenv("NFS_MODE");
        if (mode && std::strcmp(mode, "modern") == 0 && switch_on("NFS_READS_FROM_FIELD")) setenv("PS2_CD_FROM_FIELD", "1", 1);
    }
    return true;
}();

}

}

NFS_NATIVE(game::sound_Update_hook, "sound::Update", native::port::sound_update);
