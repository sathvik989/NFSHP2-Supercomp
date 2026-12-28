// H62: what an F9 report (runtime quick_keys.inc, info.txt) says about the game: the build and the port's commit, Original /
// Modern, the native renderer's settings, and what the game is doing (front end or race, the 30 fps lock, the race's track and
// the player's car). Read at the report's safe point (the emulation thread); reads only.

#include "compose.hpp"
#include "players.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_mode.hpp"

#include "ps2/disc.hpp"
#include "ps2/gpu_access.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstdio>
#include <string>

#ifndef PS2_NATIVE_COMMIT
#define PS2_NATIVE_COMMIT "unknown"
#endif
#ifndef PS2_SOURCE_COMMIT
#define PS2_SOURCE_COMMIT "unknown"
#endif

namespace native::report_lines {

// (H171; before: the game ran on without its files and without a word) the two files all of the game's data is in must be on the disc
// image and inside it - an image copied only in part has their names but not their ends. Else the player is told and the run ends.
static void check_disc() {
    if (!ps2::disc::is_open()) return;
    for (const char *name : {"NFSHP2/ZDIR.BIN", "NFSHP2/ZZDATA.BIN"}) {
        const auto e = ps2::disc::find(name);
        const bool whole = e && e->sector + static_cast<std::uint64_t>((e->size + ps2::disc::kSector - 1) / ps2::disc::kSector) <= ps2::disc::sector_count();
        if (whole) continue;
        ps2::fatal(std::string("The game cannot start: its data file ") + name + (e ? " is cut short" : " is missing") + " in the disc image.\n\n"
                   "The disc image is damaged or incomplete (or not Need For Speed Hot Pursuit 2 for the PlayStation 2). "
                   "Copy the image again from your own disc and run the setup once more.");
    }
}

// (H169, DEV_TOOLKIT_PLAN.md 5) the build in the LOG, once at the start: a player's log said neither which version it was nor
// whether the build had AVX2 code (GitHub issues 1 / 16 took a day for that)
void log_build() {
    static bool said = false;
    if (said) return;
    said = true;
    check_disc();
#if defined(__AVX2__)
    const char *code = "AVX2 code";
#elif defined(__aarch64__)
    const char *code = "ARM code";
#else
    const char *code = "NO AVX2 code (the scalar paths)";
#endif
#if defined(__x86_64__) || defined(__i386__)
    const char *cpu = __builtin_cpu_supports("avx2") ? "this processor has AVX2" : "this processor has NO AVX2";
#else
    const char *cpu = "not an x86 processor";
#endif
    std::fprintf(stderr, "[build] %s; port %s, tools %s, built %s; %s; %s\n", game::kRelease ? "nfshp2release" : "nfshp2beta", PS2_NATIVE_COMMIT, PS2_SOURCE_COMMIT,
                 __DATE__, code, cpu);
}

namespace {

std::string line(const char *label, const std::string &value) {
    std::string t = "    ";
    t += label;
    t.append(std::string(label).size() < 22 ? 22 - std::string(label).size() : 1, ' ');
    return t + value + "\n";
}

std::string number(std::uint32_t v) { return std::to_string(static_cast<std::int32_t>(v)); }

// a C string in game memory (at most n characters)
std::string text_at(std::uint32_t at, std::uint32_t n) {
    std::string s;
    for (std::uint32_t i = 0; at && i < n; ++i) {
        const char ch = guest::rd<char>(at + i);
        if (!ch) break;
        s += ch >= 32 && ch < 127 ? ch : '?';
    }
    return s;
}

std::string lines() {
    std::string t;
    t += line("build:", game::kRelease ? "nfshp2release (the release)" : "nfshp2beta (the beta A1.56)");
    t += line("port commit:", std::string(PS2_NATIVE_COMMIT) + " (native/, the root repository, at configure time)");
    t += line("tools commit:", std::string(PS2_SOURCE_COMMIT) + " (tools/ps2-native-recomp, the game build's configure time)");
    const bool modern = native::modern_mode::on();
    t += line("mode:", modern ? "Modern (NFS_MODE=modern)" : "Original");
    if (modern) {
        static const char *const handling[3] = {"classic", "extreme", "debug"};
        const int h = native::modern_mode::handling();
        t += line("handling:", h >= 0 && h < 3 ? handling[h] : std::to_string(h));
    }
    t += line("memory:", std::to_string(ps2::ram_size() >> 20) + " MB");
    t += line("display scale:", std::to_string(ps2::gs::gpu::display_scale()) + " (across " + std::to_string(ps2::gs::gpu::display_scale_x()) + ")");
    t += line("widescreen:", ps2::g_options.widescreen ? "on" : "off");
    static const char *const fog[4] = {"native", "the game's own (NFS_NATIVE_FOG=0)", "off (F6)", "native at half strength (F6)"};
    const int f = native::fog_mode();
    t += line("fog:", f >= 0 && f < 4 ? fog[f] : std::to_string(f));
    const std::uint32_t in_game = ps2::ld32(game::InGameFlag);
    t += line("in a race:", in_game ? "yes (InGameFlag " + number(in_game) + ")" : "no, the front end (InGameFlag 0)");
    t += line("game flow state:", number(ps2::ld32(game::CurrentGameFlowState)));
    t += line("LockTo30FPS:", number(ps2::ld32(game::LockTo30FPS)) +
                                  (game::LockTo30FPS_NeedsInGame ? " (this build waits for the 2nd vsync only in races)" : ""));
    // TheRaceParameters (the same layout up to +0x310 in both builds): TrackNumber +0, NumAICars +0x34, NFSRaceMode +0x254
    const std::uint32_t rp = game::TheRaceParameters;
    t += line("race:", "track " + number(ps2::ld32(rp)) + ", " + number(ps2::ld32(rp + 0x30u)) + " player(s), " + number(ps2::ld32(rp + 0x34u)) +
                           " AI, race type " + number(ps2::ld32(rp + 0x20u)) + ", NFS mode " + number(ps2::ld32(rp + 0x254u)) + " (0 classic, 1 extreme), cops " +
                           number(ps2::ld32(rp + 0x25Cu)));
    // the player's car: Player::pPlayersByIndex[0] -> MyCar (+4) -> pCarTypeInfo (+0xC) -> CarTypeName (+0)
    const std::uint32_t player = ps2::ld32(native::players::by_index());
    const std::uint32_t car = player ? ps2::ld32(player + 4) : 0;
    const std::uint32_t info = car ? ps2::ld32(car + 0xC) : 0;
    const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
    if (info && array && info >= array && (info - array) % 0x560u == 0)
        t += line("player's car:", text_at(info, 32) + " (car type " + std::to_string((info - array) / 0x560u) + ")");
    else
        t += line("player's car:", "none (no player car now)");
    return t;
}

const bool g_registered = (ps2::set_report_lines(lines), true);

}  // namespace

}  // namespace native::report_lines
