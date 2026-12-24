// The demo the front end starts after the menus sit idle (BeginDemoModeTimeout) in Modern mode (the lead's F9, 2026-12-19:
// "LOADING..." forever).
//
// ConsiderStartDemoMode asks DemoModeReplay::ConsiderLaunching for one of EA's five recorded demos (on the disc: a race's
// snapshots and pad input, played back by the same physics); when there is none it starts a live one, four AI racers with
// cops (FrontendDatabase::StartDemoMode, AIDemoMode). A snapshot restores the race object by object without lengths or
// checks, so the race must be the recorded one exactly. Modern's is not (our cars among the racers, the handling): the read
// runs out of step and tCopManager::DoSnapshot (release 0x00223B70, its CopSpeakers loop at 0x00224058) never finds its
// end mark. So in Modern there is no recorded demo, always the live one; Original plays EA's.

#include "game/game.hpp"
#include "modern_mode.hpp"

#include "ps2/generated.hpp"
#include "ps2/native.hpp"

namespace native::attract_demo {

namespace {

// bool DemoModeReplay::ConsiderLaunching(DemoModeReplay *)
bool consider_launching(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return false;
    c.r[2].d[0] = 0;
    return true;
}

}  // namespace

}  // namespace native::attract_demo

NFS_NATIVE(game::DemoModeReplay_ConsiderLaunching_hook, "DemoModeReplay::ConsiderLaunching", native::attract_demo::consider_launching);
