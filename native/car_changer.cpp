// The in-race car changer (the lead 2026-11-26: "make an ingame car changer that i can access from the pause menu? map it
// to L2, make the order the same as it appears in the car select"). Modern mode, in a race, the pause menu up: L2 opens a
// list over it (hud_label.cpp's panel, the game's font) of the car select's cars in its order (new_cars.cpp records the
// list each time the car select builds it, and keeps it beside the memory card):
//   Up / Down  pick         Left / Right  ten at a time         Cross  race in it         L2 / Circle / Start  close
// Cross reloads the race as RaceCoordinator's "next race" does without setting up a new one (ChangeState(RCSTATE_NONE),
// SendMessage(RC_NEXT_RACE, 0): the track-specific part unloaded and loaded again, the cars rebuilt from TheRaceParameters).
// The car models are not in that part (GameFlowLoadingTrackCommonPart1 loads them once per track), so a hook on
// BeginGameFlowLoadingTrackSpecific (the unload's last step changes to it in the same ServiceGameFlow pass; the race's cars
// are gone by then) swaps the player's car in the car loader first: CarLoader::Unload(its RideInfo) (freed at once:
// RemoveUnusedCarsAndSkins), the RideInfo's type / skin set, CarLoader::Load (its InstanceIndex), BeginLoading (its files
// queue before the track's, which the hooked function queues next: in before the race builds its cars; a wait for it in place,
// ServiceResourceLoading in a loop, never finished: 100000 services, the texture pack advances in the main loop). That is before
// the hooked function counts the free memory (FreeMemoryBeforeLoadingTrackSpecific), so the game's leak check at the next
// unload still balances. The player's RideInfo: TheRaceParameters.pDriverInfoTable +0x304 (DriverInfo 0x18: DriverType +8
// = 1 for the player, CurrentRideInfo +0xC {CarType, InstanceIndex +4, SkinNumber +5, HasDash +6}). Its skin: the car's
// first offered one (CarTypeInfo AvailableSkinNumbers +0x544). The race starts again from the grid.

#include "car_changer.hpp"
#include "release_build.hpp"
#include "photo_mode.hpp"

#include "hud_label.hpp"
#include "modern_mode.hpp"
#include "new_cars.hpp"
#include "players.hpp"
#include "tuning_panel.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace native::car_changer {

namespace {

constexpr std::uint16_t kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7, kStart = 1u << 3, kL2 = 1u << 8;
constexpr std::uint16_t kCircle = 1u << 13, kCross = 1u << 14;
constexpr std::uint32_t kInfoSize = 0x560, kDriverInfoSize = 0x18, kPlayerDriver = 1;
constexpr std::uint32_t kRcStateNone = 0, kRcNextRace = 9;
constexpr int kShown = 15;  // rows on screen at once

struct State {
    bool open = false, releasing = false;
    int lit = 0, held_frames = 0;
    std::uint16_t last = 0;
} g;

bool paused() {
    const std::uint32_t menu = guest::rd<std::uint32_t>(game::pPauseMenu);
    return menu && guest::rd<std::uint32_t>(menu) != 0;  // (PauseMenu::State: ePAUSE_NOT_PAUSED 0)
}

std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        int r = 4;
        for (std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        ps2::call(c, fn, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}

// the player's DriverInfo in the race's table (0: none)
std::uint32_t player_driver() {
    const std::uint32_t table = guest::rd<std::uint32_t>(game::TheRaceParameters + 0x304u);
    const std::int32_t count = guest::rd<std::int32_t>(game::TheRaceParameters + 0x308u);
    for (std::int32_t i = 0; table && i < count && i < 16; ++i) {
        const std::uint32_t d = table + static_cast<std::uint32_t>(i) * kDriverInfoSize;
        if (guest::rd<std::uint32_t>(d + 8u) == kPlayerDriver) return d;
    }
    return 0;
}

std::uint32_t g_watch = 0;     // the swapped RideInfo until the log says it is in
std::int32_t g_pending = -1;  // the car type to swap in at the reload (-1: none)

void change_to(ps2::Cpu &c, std::int32_t type) {
    const std::uint32_t d = player_driver(), rc = guest::rd<std::uint32_t>(game::pRaceCoordinator);
    if (!d || !rc) return;
    g_pending = type;
    std::fprintf(stderr, "[cars] car changer: the race again in car type %d (was %d)\n", type, guest::rd<std::int32_t>(d + 0xCu));
    call(c, game::RaceCoordinator_ChangeState, {rc, kRcStateNone});
    call(c, game::RaceCoordinator_SendMessage, {rc, kRcNextRace, 0u});
}

bool begin_loading_track_specific(ps2::Cpu &c) {
    if (g_pending < 0) return false;
    const std::int32_t type = g_pending;
    g_pending = -1;
    const std::uint32_t d = player_driver(), array = guest::rd<std::uint32_t>(game::CarTypeInfoArray);
    if (!d || !array) return false;
    const std::uint32_t ride = d + 0xCu, loader = game::TheCarLoader;
    call(c, game::CarLoader_Unload, {loader, ride});
    const std::uint8_t skin = guest::rd<std::uint8_t>(array + static_cast<std::uint32_t>(type) * kInfoSize + 0x544u);
    ps2::st32(ride, static_cast<std::uint32_t>(type));  // RideInfo.Type
    ps2::st8(ride + 5u, skin);                          // .SkinNumber
    ps2::st8(ride + 4u, static_cast<std::uint8_t>(call(c, game::CarLoader_Load, {loader, ride})));  // .InstanceIndex
    call(c, game::CarLoader_BeginLoading, {loader, 0u});
    g_watch = ride;
    std::fprintf(stderr, "[cars] car changer: car type %d (skin %u) loading (car loader busy %u)\n", type, skin, guest::rd<std::uint32_t>(loader + 0xCu));
    return false;  // the game's own BeginGameFlowLoadingTrackSpecific runs: its track files queue after the car's
}
PS2_NATIVE(game::BeginGameFlowLoadingTrackSpecific_hook, "BeginGameFlowLoadingTrackSpecific", begin_loading_track_specific);

// NFS_CHANGER_SCRIPT="<frame>:<button> ..." (test runs): buttons held 2 frames at those frames (up down left right l2 cross circle)
std::uint16_t scripted() {
    static const std::vector<std::pair<std::uint64_t, std::uint16_t>> list = [] {
        std::vector<std::pair<std::uint64_t, std::uint16_t>> v;
        const char *e = std::getenv("NFS_CHANGER_SCRIPT");
        std::istringstream in(e ? e : "");
        const std::pair<const char *, std::uint16_t> names[] = {{"up", kUp}, {"down", kDown}, {"left", kLeft}, {"right", kRight},
                                                                {"l2", kL2}, {"cross", kCross}, {"circle", kCircle}};
        for (std::string w; in >> w;)
            if (const std::size_t c = w.find(':'); c != std::string::npos)
                for (const auto &[n, bit] : names)
                    if (w.substr(c + 1) == n) v.push_back({std::strtoull(w.c_str(), nullptr, 10), bit});
        return v;
    }();
    std::uint16_t b = 0;
    const std::uint64_t f = ps2::frame_count();
    for (const auto &[at, bit] : list)
        if (f >= at && f < at + 2) b |= bit;
    return b;
}

}  // namespace

bool is_open() { return g.open || g.releasing; }

void change_car(ps2::Cpu &c, int type) { change_to(c, type); }
int player_car() {
    const std::uint32_t d = player_driver();
    return d ? guest::rd<std::int32_t>(d + 0xCu) : -1;
}

void tick(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return;
    if (g_watch && call(c, game::CarLoader_IsLoaded, {game::TheCarLoader, g_watch, 0u})) {
        std::fprintf(stderr, "[cars] car changer: the new car is loaded (frame %llu, race stage %d)\n", static_cast<unsigned long long>(ps2::frame_count()),
                     guest::rd<std::uint32_t>(native::players::by_index()) ? 1 : 0);
        g_watch = 0;
    }
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    const std::uint16_t now = static_cast<std::uint16_t>(ps2::host_buttons() | scripted()), pressed = static_cast<std::uint16_t>(now & ~g.last);
    g.last = now;
    if (g.releasing && !now) g.releasing = false, ps2::set_pad_capture(false);
    if (!player || !paused() || native::photo_mode::active()) {  // (H119: not over photo mode)
        if (g.open || g.releasing) g.open = g.releasing = false, ps2::set_pad_capture(false);
        return;
    }
    const auto &list = native::new_cars::car_select_order();
    if (!g.open) {
        if (g.releasing || !(pressed & kL2) || native::tuning_panel::is_open() || ps2::lan_by_steps()) return;  // (not in a LAN race)
        if (native::release_build()) return;  // (cut 6, RELEASE_CUTS.md: no car changer in the release; photo_mode's scripted swaps still work)
        g.open = true, ps2::set_pad_capture(true);
        // the car the player drives now lit
        const std::uint32_t d = player_driver();
        const std::int32_t mine = d ? guest::rd<std::int32_t>(d + 0xCu) : -1;
        g.lit = 0;
        for (std::size_t i = 0; i < list.size(); ++i)
            if (list[i].type == mine) g.lit = static_cast<int>(i);
        return;
    }
    if (pressed & (kL2 | kCircle | kStart)) {
        g.open = false, g.releasing = true;
        return;
    }
    const int n = static_cast<int>(list.size());
    if (n > 0) {
        if (pressed & kUp) g.lit = (g.lit + n - 1) % n;
        if (pressed & kDown) g.lit = (g.lit + 1) % n;
        const std::uint16_t lr = now & (kLeft | kRight);
        g.held_frames = lr ? g.held_frames + 1 : 0;
        if ((pressed & (kLeft | kRight)) || (g.held_frames > 20 && g.held_frames % 6 == 0))
            g.lit = std::clamp(g.lit + (now & kRight ? 10 : -10), 0, n - 1);
        if (pressed & kCross) {
            g.open = false, g.releasing = true;
            change_to(c, list[static_cast<std::size_t>(g.lit)].type);
            return;
        }
    }
    hud_label::Panel p;
    const std::uint32_t d = player_driver();
    const std::int32_t mine = d ? guest::rd<std::int32_t>(d + 0xCu) : -1;
    char title[64];
    std::snprintf(title, sizeof title, "Change car   %d of %d", n ? g.lit + 1 : 0, n);
    p.title = title;
    if (n == 0) p.rows.push_back("Open the car select once first"), p.values.push_back("");
    const int first = std::clamp(g.lit - kShown / 2, 0, std::max(0, n - kShown));
    for (int i = first; i < std::min(n, first + kShown); ++i) {
        p.rows.push_back(list[static_cast<std::size_t>(i)].name);
        p.values.push_back(list[static_cast<std::size_t>(i)].type == mine ? "driving" : "");
    }
    p.lit = n ? g.lit - first : -1;
    p.help = "Up Down pick   Left Right ten   Cross race in it";
    p.help2 = "The race starts again   L2 or Circle close";
    hud_label::set_panel(p);
}

}  // namespace native::car_changer
