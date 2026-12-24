#include "coupling_probe.hpp"

#include "../game/game.hpp"
#include "../guest_types.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace native::port {

bool coupling_skip(const char *item) {
    static const std::string list = [] {
        const char *v = std::getenv("NFS_COUPLING_SKIP");
        if (v && *v) std::fprintf(stderr, "[coupling] NFS_COUPLING_SKIP=%s: left out while a race is in progress (an experiment)\n", v);
        return v ? std::string(",") + v + "," : std::string();
    }();
    if (list.empty()) return false;
    // (H132 step 0) `work`: every item but the frame itself - eDisplayFrame runs (its waits, its swap, its chains), its drawing
    // work does not: scenery, culling, cars, hud, map, models (eModel::Render / RenderStrips: the sky, wheels, objects), polys
    // (ePoly::Render / Render3D, eEndStrip), direct (eAttachDirectData: particles), layers (FlailerRenderManager::RenderLayer),
    // adddata (eDmaDataList::AddData: nothing reaches a list)
    static const bool work = list.find(",work,") != std::string::npos;
    const std::string name = item;
    if (!(work && name != "display" && name != "lock30") && list.find("," + name + ",") == std::string::npos) return false;
    const std::uint32_t world = guest::rd<std::uint32_t>(game::pCurrentWorld);
    const std::uint32_t coordinator = guest::rd<std::uint32_t>(game::pRaceCoordinator);
    static const bool dbg = std::getenv("NFS_COUPLING_DEBUG") != nullptr;
    static unsigned n = 0;
    if (dbg && (++n % 300) == 0)
        std::fprintf(stderr, "[coupling] world %08X coordinator %08X state %u\n", world, coordinator, coordinator ? guest::rd<std::uint32_t>(coordinator) : 0u);
    // RCSTATE_RACE_IN_PROGRESS (3); an AI demo race (ai_demo = 1: the 16-racer set) runs in state 8
    const std::uint32_t state = coordinator ? guest::rd<std::uint32_t>(coordinator) : 0u;
    return world && (state == 3 || state == 8);
}

}  // namespace native::port
