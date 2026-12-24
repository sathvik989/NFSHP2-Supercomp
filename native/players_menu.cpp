// H109 phase 6 (the lead, 2026-11-18: "make it Three Players and Four Players selectable in the same way the vanilla game
// selects one and two player"): the game's own player count, two more steps.
//
// The game's: the challenge screen (ChallengeScreen, its DataChallengeScreen first: mNumPlayers +0, the screen hash +0x14)
// has the player count item (menu item 0x52E039F3, its text object 0x164EB99A). ChallengeScreen::OnPadLeftRight steps it
// with MaybeChangeNumPlayers(data, mNumPlayers +- 1) (1 <-> 2: 0 -> 2, 3 -> 1; one player without a controller in port 2)
// and, when that answers "changed", plays the item's change animation (the arrows' flash, its own sound) and runs
// ChallengeScreen::ResyncChangeables, which writes the count's text: language ids 20003 / 20004 (One / Two Player).
// Ours (Modern mode with the moved tables: players.hpp moved()):
// - MaybeChangeNumPlayers from OnPadLeftRight steps 1 -> 2 -> 3 -> 4 -> 1 (and back); the game's code is run for the
//   value it knows (2 for 3 / 4: its controller check, its write), so the screen, Fred (saved on the memory card: the
//   game's own values only) and every reader of the count see two players; 3 / 4 is ours (g_chosen), read by
//   players::wanted_players (the 4-way car select, players 3 / 4 in the race). Its answer "changed" is ours (the shown
//   count), so the game animates every step as its own;
// - ResyncChangeables: the game's, then for 3 / 4 the text object gets our language id, answered by GetTranslatedString
//   (handling_menu.cpp) with the game's own "Two Player" text (20004) whose first word is made "Three" / "Four" (in the
//   game's case).
// Be A Cop's setup screen (BeACopChallengeSetup) has the same count item, stepped and written the same way (H109 phase 7).
// Any other caller of MaybeChangeNumPlayers (MakeJoystickArrowsRight: one player when no second controller): the game's,
// and 3 / 4 is dropped when it leaves two players. Original: the game's code only.

#include "players_menu.hpp"

#include "game/game.hpp"
#include "modern_mode.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>

namespace native::players_menu {

namespace {

constexpr std::uint32_t kCountText = 0x164EB99Au;  // the player count's text object
constexpr std::uint32_t kTwoPlayerText = 20004u;
constexpr std::uint32_t kThreeText = 0x7F0F0003u, kFourText = 0x7F0F0004u;  // our language ids (not the game's; 0x7F0D0101.. are the new cars')
constexpr std::uint32_t kWords = native::players::kPlayerWords;            // char[2][0x20]: the two texts

int g_chosen = -1;
bool g_reentry = false;

bool on() { return native::modern_mode::on() && native::players::moved(); }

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

// the count the screen shows for the game's value (two: ours when 3 / 4 was chosen)
int shown(std::int32_t game_value) {
    const int ours = g_chosen >= 0 ? g_chosen : native::players::wanted_players();
    return game_value == 2 && ours >= 3 ? ours : game_value;
}

// bool MaybeChangeNumPlayers(DataChallengeScreen &data, int players)
bool maybe_change_num_players(ps2::Cpu &c) {
    if (g_reentry || !on()) return false;
    const std::uint32_t data = c.r[4].w[0];
    const std::int32_t asked = static_cast<std::int32_t>(c.r[5].w[0]), old = static_cast<std::int32_t>(ps2::ld32(data));
    const int before = shown(old);
    std::int32_t value = asked;
    int want = 0;
    const std::uint32_t ra = c.r[31].w[0];
    if (ra == game::ChallengeScreen_NumPlayersStep_ra || ra == game::BeACop_NumPlayersStep_ra) {  // a step left / right
        want = before + (asked > old ? 1 : -1);
        if (want > 4) want = 1;
        if (want < 1) want = 4;
        value = want > 2 ? 2 : want;
    }
    g_reentry = true;
    call(c, game::MaybeChangeNumPlayers_hook, {data, static_cast<std::uint32_t>(value)});
    g_reentry = false;
    const std::int32_t now = static_cast<std::int32_t>(ps2::ld32(data));
    if (want) g_chosen = want >= 3 && now == 2 ? want : 0;
    else if (now != 2) g_chosen = 0;
    c.r[2].sd[0] = shown(now) != before ? 1 : 0;
    return true;
}

// void ChallengeScreen::ResyncChangeables(ChallengeScreen *)
bool resync_changeables(ps2::Cpu &c) {
    if (g_reentry || !on()) return false;
    const std::uint32_t self = c.r[4].w[0];
    g_reentry = true;
    call(c, game::ChallengeScreen_ResyncChangeables_hook, {self});
    g_reentry = false;
    const int n = shown(static_cast<std::int32_t>(ps2::ld32(self)));
    if (n >= 3) call(c, game::FlailerSetLanguageID, {ps2::ld32(self + 0x14u), kCountText, n == 3 ? kThreeText : kFourText});
    return true;
}

// void BeACopChallengeSetup::ResyncChangeables(BeACopChallengeSetup *): its screen hash +0, its data (mNumPlayers) +4; the
// same count text object. Be A Cop with 3 / 4: the game's two-player one (player 1 the cop, player 2 a racer: one human
// cop, tCopManager::nPlayerCopIndex), players 3 / 4 racers too (players.cpp: they take AI racers' places)
bool be_a_cop_resync_changeables(ps2::Cpu &c) {
    if (g_reentry || !on()) return false;
    const std::uint32_t self = c.r[4].w[0];
    g_reentry = true;
    call(c, game::BeACopChallengeSetup_ResyncChangeables_hook, {self});
    g_reentry = false;
    const int n = shown(static_cast<std::int32_t>(ps2::ld32(self + 4u)));
    if (n >= 3) call(c, game::FlailerSetLanguageID, {ps2::ld32(self), kCountText, n == 3 ? kThreeText : kFourText});
    return true;
}

}  // namespace

int chosen() { return g_chosen; }
void choose(int n) { g_chosen = n >= 3 && on() ? n : 0; }

std::uint32_t text(ps2::Cpu &c, std::uint32_t id) {
    if (id != kThreeText && id != kFourText) return 0;
    const std::uint32_t at = kWords + (id == kFourText ? 0x20u : 0u);
    if (ps2::ld8(at) == 0) {  // made once from the game's "Two Player"
        const std::uint32_t two = call(c, game::GetTranslatedString, {kTwoPlayerText});
        std::string s;
        for (std::uint32_t i = 0; two && i < 0x40; ++i) {
            const char ch = static_cast<char>(ps2::ld8(two + i));
            if (!ch) break;
            s += ch;
        }
        const std::size_t space = s.find(' ');
        const std::string first = space == std::string::npos ? s : s.substr(0, space), rest = space == std::string::npos ? "" : s.substr(space);
        bool upper = !first.empty();
        for (const char ch : first) upper = upper && !std::islower(static_cast<unsigned char>(ch));
        std::string word = id == kFourText ? (upper ? "FOUR" : "Four") : (upper ? "THREE" : "Three");
        s = word + (s.empty() ? std::string(upper ? " PLAYER" : " Player") : rest);
        if (s.size() > 0x1F) s.resize(0x1F);
        for (std::size_t i = 0; i <= s.size(); ++i) ps2::st8(at + static_cast<std::uint32_t>(i), i < s.size() ? static_cast<std::uint8_t>(s[i]) : 0u);
        std::fprintf(stderr, "[players] the player count's text: \"%s\"\n", s.c_str());
    }
    return at;
}

}  // namespace native::players_menu

NFS_NATIVE(game::MaybeChangeNumPlayers_hook, "MaybeChangeNumPlayers", native::players_menu::maybe_change_num_players);
NFS_NATIVE(game::ChallengeScreen_ResyncChangeables_hook, "ChallengeScreen::ResyncChangeables", native::players_menu::resync_changeables);
NFS_NATIVE(game::BeACopChallengeSetup_ResyncChangeables_hook, "BeACopChallengeSetup::ResyncChangeables", native::players_menu::be_a_cop_resync_changeables);
