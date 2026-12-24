// (the lead, 2026-12-24) "add a Merry Christmas! line under the Game settings loaded successfully line, should only display on 25th
// of december", then "add the "Merry Christmas!" thing to when the game says no saved data found as well, I want it in those exact
// words". The memory card screen's message is nine text lines (MEMCARD_LINE_01 .. _09, 25 apart; the game fills and shows the ones
// it needs, the rest hidden): while line 1 says the settings were loaded or that none were found (the game's English words) on 25
// December by the machine's clock, the first hidden line under the message says "Merry Christmas!" and is shown; when line 1 says
// anything else, it is hidden again. Only what is drawn (a hidden line's words); NFS_CHRISTMAS=1: any day (to see it).

#include "christmas.hpp"

#include "modern_mode.hpp"

#include "ps2/memory.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace native::christmas {

namespace {

constexpr std::uint32_t kLine1 = 0x0783BEBFu, kLine9 = 0x0783BEC7u;  // MEMCARD_LINE_01 .. _09's name hashes (one apart)
// the game's English words of the two messages it goes under (the lead, 2026-12-24: "add the "Merry Christmas!" thing to when the
// game says no saved data found as well")
constexpr const char *kAfter[] = {"Game settings loaded successfully", "No saved game settings found"};
constexpr char kWords[] = "Merry Christmas!";

bool today() {
    static const bool on = [] {
#if !(defined(NFS_RELEASE_BUILD) && NFS_RELEASE_BUILD)  // (the lead: "only on the 25th would it show up" - the release has no switch)
        if (const char *e = std::getenv("NFS_CHRISTMAS"); e && *e == '1') return true;
#endif
        const std::time_t now = std::time(nullptr);
        std::tm t{};
#ifdef _WIN32
        localtime_s(&t, &now);
#else
        localtime_r(&now, &t);
#endif
        return t.tm_mon == 11 && t.tm_mday == 25;
    }();
    return on;
}

bool starts(std::uint32_t chunk, const char *words) {
    for (std::uint32_t k = 0; words[k]; ++k)
        if (ps2::ld8(chunk + 0x64u + k) != static_cast<std::uint8_t>(words[k])) return false;
    return true;
}
bool ours(std::uint32_t chunk) { return starts(chunk, kWords); }

std::uint32_t g_line = 0;  // the line we show the words on

}  // namespace

void text_drawn(std::uint32_t chunk) {
    if (!chunk || ps2::ld32(chunk + 0x08u) != kLine1 || !native::modern_mode::on() || !today()) return;
    bool after = false;
    for (const char *w : kAfter) after = after || starts(chunk, w);
    if (after && ps2::ld8(chunk + 0x29u)) {
        if (g_line && ps2::ld8(g_line + 0x29u) && ours(g_line)) return;  // (shown)
        // the first hidden line under the message's (the screen's list: the lines follow line 1, one name hash apart)
        g_line = 0;
        std::uint32_t at = chunk;
        for (int k = 0; k < 8; ++k) {
            const std::uint32_t next = ps2::ld32(at);
            if (!next || ps2::ld32(next + 0x08u) != ps2::ld32(at + 0x08u) + 1u || ps2::ld32(next + 0x08u) > kLine9) break;
            at = next;
            if (!ps2::ld8(at + 0x29u)) {
                g_line = at;
                break;
            }
        }
        if (!g_line) return;
        for (std::uint32_t k = 0; k < sizeof kWords; ++k) ps2::st8(g_line + 0x64u + k, static_cast<std::uint8_t>(kWords[k]));  // (room 40)
        ps2::st32(g_line + 0x60u, 0);  // LanguageID: its own words
        ps2::st8(g_line + 0x29u, 1), ps2::st8(g_line + 0x2Bu, 1);  // Visible, DirtyFlag
    } else if (g_line) {
        if (ours(g_line)) ps2::st8(g_line + 0x29u, 0), ps2::st8(g_line + 0x2Bu, 1);
        g_line = 0;
    }
}

}  // namespace native::christmas
