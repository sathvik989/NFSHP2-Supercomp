// H77: NFS_AI_PROFILE=1, where an AI's full think spends its time (the 16-racer runs' AICarController::Think spikes up
// to 17 ms: the stutter log counts the game code our ai_think hook runs for the AI past the 8th as that hook's own time).
// The big steps of AICarController::Think are timed one by one: ExecuteCurrentAction (the current action's points to
// drive, its DrivingChoice / DriveTarget), InterruptAction, DoStickyDecisions and AIDriver::ChooseNewAction (every
// action's fitness against the nearby cars). With the switch on, each hook runs the game's function itself and times it;
// every 600 frames one line per step (calls a frame, ms a frame, the worst single call), and a line for any single call
// over 2 ms (frame, the car's type, the step). Off (the default): each hook returns at once and the game's code runs as
// always. Diagnostics only: no game state is touched either way (the same code runs, inside our call).

#include "game/game.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <utility>
#include <vector>

namespace native::ai_profile {

namespace {

enum Step { kExecute, kInterrupt, kSticky, kChoose, kSteps };
constexpr const char *kNames[kSteps] = {"ExecuteCurrentAction", "InterruptAction", "DoStickyDecisions", "AIDriver::ChooseNewAction"};
constexpr std::uint32_t kFunctions[kSteps] = {game::AICarController_ExecuteCurrentAction, game::AICarController_InterruptAction,
                                              game::AICarController_DoStickyDecisions, game::AIDriver_ChooseNewAction};

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_AI_PROFILE"); return e && *e == '1'; }();
    return v;
}

struct Totals {
    double ms[kSteps] = {}, worst[kSteps] = {};
    std::uint64_t calls[kSteps] = {};
    std::uint64_t first = 0;
} g_totals;
bool g_inside[kSteps] = {};

// (2026-12-13) the collision prediction under the steps: calls and inclusive time, per slow call and per 600 frames
enum Part { kWho, kWill, kObbs, kWhen, kParts };
constexpr const char *kPartNames[kParts] = {"WhoWillThisDriveTargetHit", "WillIHitThisCar", "MakeOBBsForDriveTarget", "WhenWillOverlapOccur2D"};
constexpr std::uint32_t kPartFunctions[kParts] = {game::CarCollisionPredict_WhoWillThisDriveTargetHit, game::CarCollisionPredict_WillIHitThisCar,
                                                  game::CarCollisionPredict_MakeOBBsForDriveTarget, game::WhenWillOverlapOccur2D};
struct Parts {
    double ms[kParts] = {};
    std::uint64_t calls[kParts] = {};
} g_parts_now, g_parts_total;
bool g_part_inside[kParts] = {};

std::map<std::uint32_t, std::pair<double, std::uint64_t>> g_who_callers;
std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint64_t> g_will_answers;
double g_will_budget = 0;
long long g_will_budget_max = 0;

void report() {
    const std::uint64_t f = ps2::frame_count();
    if (!g_totals.first) g_totals.first = f;
    if (f - g_totals.first < 600) return;
    const double frames = static_cast<double>(f - g_totals.first);
    for (int k = 0; k < kSteps; ++k)
        std::fprintf(stderr, "[ai profile] frames %llu-%llu %s: %.1f calls, %.3f ms a frame, worst call %.2f ms\n",
                     static_cast<unsigned long long>(g_totals.first), static_cast<unsigned long long>(f), kNames[k],
                     static_cast<double>(g_totals.calls[k]) / frames, g_totals.ms[k] / frames, g_totals.worst[k]);
    for (int k = 0; k < kParts; ++k)
        std::fprintf(stderr, "[ai profile] frames %llu-%llu   %s: %.1f calls, %.3f ms a frame\n", static_cast<unsigned long long>(g_totals.first),
                     static_cast<unsigned long long>(f), kPartNames[k], static_cast<double>(g_parts_total.calls[k]) / frames, g_parts_total.ms[k] / frames);
    for (const auto &[ra, e] : g_who_callers)
        std::fprintf(stderr, "[ai profile]     WhoWill.. called from 0x%08X: %.1f calls, %.3f ms a frame\n", ra, static_cast<double>(e.second) / frames, e.first / frames);
    {
        std::uint64_t all = 0;
        for (const auto &[a, n] : g_will_answers) all += n;
        int shown = 0;
        std::vector<std::pair<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>>> by;
        for (const auto &[a, n] : g_will_answers) by.push_back({n, a});
        std::sort(by.rbegin(), by.rend());
        for (const auto &[n, a] : by)
            if (shown++ < 4) std::fprintf(stderr, "[ai profile]     WillIHit.. answers %u with time 0x%08X: %.1f %% of %llu\n", a.first, a.second, 100.0 * static_cast<double>(n) / static_cast<double>(std::max<std::uint64_t>(all, 1)), static_cast<unsigned long long>(all));
        std::fprintf(stderr, "[ai profile]     WillIHit.. %zu different answers; cycles a call %.0f, most %lld\n", g_will_answers.size(), g_will_budget / static_cast<double>(std::max<std::uint64_t>(all, 1)), g_will_budget_max);
    }
    g_who_callers.clear(), g_will_answers.clear(), g_will_budget = 0, g_will_budget_max = 0;
    g_parts_total = Parts{};
    g_totals = Totals{};
    g_totals.first = f;
}

// the game's function, timed (this in a0: an AICarController for the first three, its pCar at +0; an AIDriver for
// ChooseNewAction)
bool timed(ps2::Cpu &c, Step k) {
    if (!on() || g_inside[k]) return false;
    const std::uint32_t self = c.r[4].w[0];
    const ps2::Reg128 ra = c.r[31];
    const Parts before = g_parts_now;
    const auto t0 = std::chrono::steady_clock::now();
    {
        ps2::NoUnwind hold;
        g_inside[k] = true;
        ps2::call(c, kFunctions[k], 32);
        g_inside[k] = false;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    c.r[31] = ra;
    g_totals.ms[k] += ms, ++g_totals.calls[k], g_totals.worst[k] = std::max(g_totals.worst[k], ms);
    if (ms > 2.0) {
        const std::uint32_t car = self && k != kChoose ? ps2::ld32(self) : 0, info = car ? ps2::ld32(car + 0xCu) : 0;  // (an AIDriver's layout: not read)
        // (from .. to: steady_clock seconds - CLOCK_MONOTONIC, a `perf record -k CLOCK_MONOTONIC` sample's time)
        const double from = std::chrono::duration<double>(t0.time_since_epoch()).count();
        std::fprintf(stderr, "[ai profile] frame %llu: %s took %.2f ms (car type %d) from %.6f to %.6f\n", static_cast<unsigned long long>(ps2::frame_count()),
                     kNames[k], ms, info ? static_cast<int>(ps2::ld32(info + 0x534u)) : -1, from, from + ms / 1000.0);
        for (int p = 0; p < kParts; ++p)
            std::fprintf(stderr, "[ai profile]   in it %s: %llu calls, %.2f ms\n", kPartNames[p],
                         static_cast<unsigned long long>(g_parts_now.calls[p] - before.calls[p]), g_parts_now.ms[p] - before.ms[p]);
    }
    report();
    return true;
}

bool part(ps2::Cpu &c, Part k) {
    if (!on() || g_part_inside[k]) return false;
    const ps2::Reg128 ra = c.r[31];
    const std::uint32_t time_ptr = c.r[9].w[0];
    const long long budget0 = c.budget;
    const auto t0 = std::chrono::steady_clock::now();
    {
        ps2::NoUnwind hold;
        g_part_inside[k] = true;
        ps2::call(c, kPartFunctions[k], 32);
        g_part_inside[k] = false;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    c.r[31] = ra;
    g_parts_now.ms[k] += ms, ++g_parts_now.calls[k];
    g_parts_total.ms[k] += ms, ++g_parts_total.calls[k];
    // (who asks: WhoWillThisDriveTargetHit by its caller; what WillIHitThisCar answers: its return and the time it stores)
    if (k == kWho) {
        auto &e = g_who_callers[ra.w[0]];
        e.first += ms, ++e.second;
        // (NFS_AI_WINDOWS=<file>: every WhoWillThisDriveTargetHit call's clock times, for a profiler's samples inside them)
        static std::FILE *windows = [] { const char *w = std::getenv("NFS_AI_WINDOWS"); return w && *w ? std::fopen(w, "w") : nullptr; }();
        if (windows) {
            const double from = std::chrono::duration<double>(t0.time_since_epoch()).count();
            std::fprintf(windows, "%.7f %.7f\n", from, from + ms / 1000.0);
        }
    } else if (k == kWill) {
        ++g_will_answers[{c.r[2].w[0] & 0xFFu, time_ptr ? ps2::ld32(time_ptr) : 0u}];
        g_will_budget += static_cast<double>(budget0 - c.budget), g_will_budget_max = std::max<long long>(g_will_budget_max, budget0 - c.budget);
    }
    return true;
}

bool execute(ps2::Cpu &c) { return timed(c, kExecute); }
bool who(ps2::Cpu &c) { return part(c, kWho); }
bool will(ps2::Cpu &c) { return part(c, kWill); }
bool obbs(ps2::Cpu &c) { return part(c, kObbs); }
bool when(ps2::Cpu &c) { return part(c, kWhen); }
bool interrupt(ps2::Cpu &c) { return timed(c, kInterrupt); }
bool sticky(ps2::Cpu &c) { return timed(c, kSticky); }
bool choose(ps2::Cpu &c) { return timed(c, kChoose); }

}  // namespace

}  // namespace native::ai_profile

NFS_NATIVE(game::AICarController_ExecuteCurrentAction_hook, "AICarController::ExecuteCurrentAction", native::ai_profile::execute);
NFS_NATIVE(game::AICarController_InterruptAction_hook, "AICarController::InterruptAction", native::ai_profile::interrupt);
NFS_NATIVE(game::AICarController_DoStickyDecisions_hook, "AICarController::DoStickyDecisions", native::ai_profile::sticky);
NFS_NATIVE(game::AIDriver_ChooseNewAction_hook, "AIDriver::ChooseNewAction", native::ai_profile::choose);
NFS_NATIVE(game::CarCollisionPredict_WhoWillThisDriveTargetHit_hook, "CarCollisionPredict::WhoWillThisDriveTargetHit", native::ai_profile::who);
NFS_NATIVE(game::CarCollisionPredict_WillIHitThisCar_hook, "CarCollisionPredict::WillIHitThisCar", native::ai_profile::will);
NFS_NATIVE(game::CarCollisionPredict_MakeOBBsForDriveTarget_hook, "CarCollisionPredict::MakeOBBsForDriveTarget", native::ai_profile::obbs);
NFS_NATIVE(game::WhenWillOverlapOccur2D_hook, "WhenWillOverlapOccur2D", native::ai_profile::when);
