// H66: the race position as text past 8th (Modern mode's 16 racers, H48c). The game has texts for 1st..8th only:
//
// - The release's HUD (Player::RenderHud, changed from the beta) writes the big position's suffix ("st", "nd", "th", in
//   the player's language) by language id 0xEEAC + position: 0xEEAD..0xEEB4 for 1st..8th. Past 8th that is 0xEEB5 (another
//   text) and then ids without a string, which GetTranslatedString answers "NOT TRANSLATED PROPERLY" (the lead's 16-racer
//   report: across the top of the screen). Hooked at FlailerTextChunk::SetLanguageID (0x00140C98), only for that call
//   (its return address, release 0x00180320): ids for 9th..16th become 8th's (0xEEB4), the suffix every language uses for
//   8th and up. The beta writes fixed "st" / "nd" / "rd" / "th" there and is not touched.
// - The race over text (FormatFinishPositionForRaceOverOverlay 0x0017FAF8, both builds): GetTranslatedString(string) as
//   the format and GetTranslatedString(LanguageRaceOrdinals[pos]) ("1st".."8th"; the table has 9 entries) into it; past
//   8th the table is read beyond its end. For 9th..16th the ordinal is made from the 8th's text in the game's own pattern:
//   the 8th string's leading digits replaced by the position ("8th" -> "12th", "8e" -> "12e", "8." -> "12."), written in
//   the reserve's scratch (kScratch + 0x800, 32 bytes), then the game's bSPrintf as the function does.
// - H69: the scoring message when the player passes into a place (Player::UpdateScoring 0x0017CEE0: StartScore(
//   LastRacePosition + START_BONUS), eScoring TOOK_1ST_PLACE 16 .. TOOK_7TH_PLACE 22; there is no "took 8th"): past 7th the
//   event runs on into the next ones (8th 1ST PLACE BONUS, 9th 2ND PLACE BONUS, ..., 11th SPEEDER BUSTED, 13th BLEW THEIR
//   TIRES, 15th DynamicScoringTable[30], past its end): the lead's "blew their tires" / "racer busted" / "1st place".
//   Player::StartScore (0x0017CA70) at that call (its return address, release 0x0017ECBC) for 8th..16th: the game's own
//   StartScore with TOOK_7TH_PLACE (its sound, its points "+100", its animation), then the title: the 7th's text with its
//   digits replaced ("TOOK 7TH PLACE" -> "TOOK 12TH PLACE") into Player::strEventTitle (+0x578, release +0x584).
//   The game marks a place reached in Player::baPlaceReached[8] (+0xA28, release +0xA44) after the call: for 9th..16th
//   that store went past the array (bShownMusicTitle, CurrentJukeboxIndex, the radar / pursuit offsets, numCleanLaps):
//   s0 (the caller's pointer to it) is pointed at our own flags instead (16 a player, in the reserve, kScratch + 0x840;
//   cleared at a new race), which also keep each place's message to once a race. The game's check before the call still
//   reads past the array for 9th..16th (a set word there skips the message): the main session's toggle on that load
//   (beta 0x0017D358 / release 0x0017EC94 `lw a0,0(s0)` -> `move a0,zero`) leaves it to the flags here (8th and up from
//   ours, 1st..7th from the game's own array, read here).
//   The start bonus (Player::UpdateHud: the places behind the player's grid place, ConvertScoreString(DynamicScoringTable[
//   N + 14 - i].Score)) read the same events past 7th: those take the 7th's points (ConvertScoreString 0x0017C8E0 at that
//   call, return address 0x0017D554 / release 0x0017EE9C).
// With the raised limits only (Modern mode, 128 MB: positions past 8th never happen otherwise); NFS_POSITION_TEXT=0 turns
// it off. Original mode: both hooks return at once (the game's code runs).

#include "cops4.hpp"
#include "game/game.hpp"
#include "players.hpp"
#include "modern_memory.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace native::position_text {

namespace {

constexpr std::uint32_t kGetTranslatedString = game::GetTranslatedString, kSPrintf = game::bSPrintf, kOrdinals = game::LanguageRaceOrdinals;
constexpr std::uint32_t kSuffixCall = game::Player_RenderHud_SuffixCall_ra;  // the release only (0 on the beta: never matches)
constexpr std::uint32_t kSuffixBase = 0xEEACu, kSuffix8th = kSuffixBase + 8;
constexpr std::uint32_t kOrdinalText = native::modern_memory::kScratch + 0x800u;  // our "9th".."16th" (32 bytes)
// H69: the scoring messages past 7th
constexpr std::uint32_t kStartScore = game::Player_StartScore, kTookPlaceCall = game::Player_UpdateScoring_TookPlace_ra;
constexpr std::uint32_t kStartBonusCall = game::Player_UpdateHud_StartBonus_ra, kScoring = game::DynamicScoringTable;
constexpr std::uint32_t kScoringSize = 0x24u, kScoringScore = 0x18u, kTookFirst = 16u, kTook7th = 22u;  // ScoringStruct
constexpr std::uint32_t kBaPlaceReached = game::kRelease ? 0xA44u : 0xA28u;  // Player::baPlaceReached[8] (the release +0x1C there)
constexpr std::uint32_t kReached = native::modern_memory::kScratch + 0x840u;  // our flags: 2 players x 16 places (0x80 bytes)
constexpr std::uint32_t kReachedRace = kReached + 0x80u, kReachedLoop = kReached + 0x84u;  // the race they belong to

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_POSITION_TEXT"); return !(e && *e == '0'); }();
    return v && native::modern_memory::limits_on();
}

// the game's text for a language id (its own GetTranslatedString; a NoUnwind call)
std::uint32_t translated(ps2::Cpu &c, std::uint32_t id) {
    const ps2::Cpu saved = c;
    {
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(id);
        ps2::call(c, kGetTranslatedString, 32);
    }
    const std::uint32_t s = c.r[2].w[0];
    c = saved;
    return s;
}

// FlailerTextChunk::SetLanguageID(FlailerTextChunk*, uint id): the release's big position suffix past 8th
bool set_language_id(ps2::Cpu &c) {
    if (!kSuffixCall || c.r[31].w[0] != kSuffixCall || !on()) return false;
    const std::uint32_t id = c.r[5].w[0];
    if (id > kSuffix8th && id <= kSuffixBase + 16) c.r[5].sd[0] = static_cast<std::int32_t>(kSuffix8th);
    return false;  // the game's SetLanguageID
}

// FormatFinishPositionForRaceOverOverlay(char *output, int pos, int string)
bool format_finish_position(ps2::Cpu &c) {
    const std::int32_t pos = static_cast<std::int32_t>(c.r[5].w[0]);
    if (pos <= 8 || pos > 64 || !on()) return false;
    const std::uint32_t output = c.r[4].w[0], string = c.r[6].w[0];
    // the 8th's text: its leading digits give way to the position
    const std::uint32_t eighth = translated(c, ps2::ld32(kOrdinals + 8 * 4));
    std::string text;
    for (std::uint32_t i = 0; eighth && i < 24; ++i) {
        const char ch = static_cast<char>(ps2::ld8(eighth + i));
        if (!ch) break;
        text += ch;
    }
    std::size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') ++digits;
    const std::string ordinal = std::to_string(pos) + (digits ? text.substr(digits) : std::string());
    for (std::uint32_t i = 0; i < 31; ++i) ps2::st8(kOrdinalText + i, i < ordinal.size() ? static_cast<std::uint8_t>(ordinal[i]) : 0);
    ps2::st8(kOrdinalText + 31, 0);
    const std::uint32_t fmt = translated(c, string);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(output);
        c.r[5].sd[0] = static_cast<std::int32_t>(fmt);
        c.r[6].sd[0] = static_cast<std::int32_t>(kOrdinalText);
        ps2::call(c, kSPrintf, 32);  // as the game's tail call (v0 its result)
    }
    c.r[31] = ra;
    static int told = 0;
    if (told++ < 4) std::fprintf(stderr, "[limits] race over text: position %d as \"%s\"\n", pos, ordinal.c_str());
    return true;
}

// a text with its first run of digits replaced by n ("TOOK 7TH PLACE" -> "TOOK 12TH PLACE")
std::string with_number(const std::string &text, int n) {
    std::size_t at = 0;
    while (at < text.size() && !(text[at] >= '0' && text[at] <= '9')) ++at;
    if (at == text.size()) return text;
    std::size_t end = at;
    while (end < text.size() && text[end] >= '0' && text[end] <= '9') ++end;
    return text.substr(0, at) + std::to_string(n) + text.substr(end);
}

std::string guest_string(std::uint32_t at, std::uint32_t n) {
    std::string s;
    for (std::uint32_t i = 0; at && i < n; ++i) {
        const char ch = static_cast<char>(ps2::ld8(at + i));
        if (!ch) break;
        s += ch;
    }
    return s;
}

// our reached flags for this player (cleared when a new race begins: another Race, or the world's loop counter went back)
std::uint32_t reached_flags(std::uint32_t player) {
    const std::uint32_t race = ps2::ld32(game::pCurrentRace), loop = ps2::ld32(game::WorldLoopCounter);
    if (ps2::ld32(kReachedRace) != race || ps2::ld32(kReachedLoop) > loop) {
        for (std::uint32_t i = 0; i < 0x80u; i += 4) ps2::st32(kReached + i, 0);
        ps2::st32(kReachedRace, race);
    }
    ps2::st32(kReachedLoop, loop);
    const std::uint32_t second = ps2::ld32(native::players::by_index() + 4);
    return kReached + (player == second && second ? 0x40u : 0u);
}

bool g_reentry_score = false;

// Player::StartScore(Player*, eScoring): "took Nth place" past 7th, at UpdateScoring's call
bool start_score(ps2::Cpu &c) {
    if (native::cops4::hold_score(c.r[5].w[0])) return true;  // (H109: Be A Cop with 3 / 4, cops4.cpp)
    if (g_reentry_score || c.r[31].w[0] != kTookPlaceCall || !on()) return false;
    const std::uint32_t self = c.r[4].w[0], event = c.r[5].w[0];
    const int place = static_cast<int>(event) - static_cast<int>(kTookFirst) + 1;
    if (place < 8 || place > 16) {
        // 1st..7th: the game's own array decides (already read by the game unless the toggle made that load 0)
        if (place >= 1 && ps2::ld32(self + kBaPlaceReached + static_cast<std::uint32_t>(place - 1) * 4u)) return true;
        return false;
    }
    const std::uint32_t flag = reached_flags(self) + static_cast<std::uint32_t>(place - 1) * 4u;
    c.r[16].sd[0] = static_cast<std::int32_t>(flag);  // the caller's `sw 1, 0(s0)` after the call marks ours (not past the array)
    if (ps2::ld32(flag)) return true;                  // once a race, as the game
    const ps2::Reg128 ra = c.r[31];
    const ps2::Reg128 s0 = c.r[16];
    {
        ps2::NoUnwind hold;
        g_reentry_score = true;
        c.r[5].sd[0] = static_cast<std::int32_t>(kTook7th);
        ps2::call(c, kStartScore, 32);  // the 7th's sound, points and animation
        g_reentry_score = false;
    }
    c.r[31] = ra;
    c.r[16] = s0;
    const std::string title = with_number(guest_string(translated(c, ps2::ld32(kScoring + kTook7th * kScoringSize)), 31), place);
    const std::uint32_t to = self + game::Player_strEventTitle;
    for (std::uint32_t i = 0; i < 31; ++i) ps2::st8(to + i, i < title.size() ? static_cast<std::uint8_t>(title[i]) : 0);
    ps2::st8(to + 31, 0);
    static int told = 0;
    if (told++ < 8) std::fprintf(stderr, "[limits] scoring: place %d as \"%s\"\n", place, title.c_str());
    return true;
}

// Player::ConvertScoreString(Player*, char*): the start bonus's points for places past 7th as the 7th's
bool convert_score_string(ps2::Cpu &c) {
    if (c.r[31].w[0] != kStartBonusCall || !on()) return false;
    const std::uint32_t str = c.r[5].w[0], first = kScoring + kScoringScore;
    if (str >= first + (kTook7th + 1) * kScoringSize && str < first + 40u * kScoringSize)
        c.r[5].sd[0] = static_cast<std::int32_t>(first + kTook7th * kScoringSize);
    return false;  // the game's ConvertScoreString
}

}  // namespace

}  // namespace native::position_text

NFS_NATIVE(game::FlailerTextChunk_SetLanguageID_hook, "FlailerTextChunk::SetLanguageID", native::position_text::set_language_id);
NFS_NATIVE(game::Player_StartScore_hook, "Player::StartScore", native::position_text::start_score);
NFS_NATIVE(game::Player_ConvertScoreString_hook, "Player::ConvertScoreString", native::position_text::convert_score_string);
NFS_NATIVE(game::FormatFinishPositionForRaceOverOverlay_hook, "FormatFinishPositionForRaceOverOverlay", native::position_text::format_finish_position);
