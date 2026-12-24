// H50 (HANDLING_MENU_PLAN.md): Modern mode's third handling, "Debug" (extreme plus the car type's tuning file), in the
// game's own menus. Original mode: every hook here lets the game's code run untouched (play and both oracles unchanged).
//
// - The word: our own language id (kDebugText) answered by GetTranslatedString (0x00219170), which every Flailer text
//   chunk and popup button asks when it draws. The answer is the executable's own "Debug" (the end of "TrackPathDebug",
//   rodata 0x002B2E5F); when the game writes its handling words in capitals ("CLASSIC"), it is made "DEBUG" there, once.
// - Car select: the handling popup (CarSelector::SummonPopup: buttons 0xBF9A Classic / 0xBFA4 Extreme, Button3 unused)
//   gets Debug as its third button (param 8; the transmission popup shows three buttons on the same screen), through the
//   hook on FlailerScreenList::SummonPopup (0x0016C028). CarSelector::ScreenCallback (0x00194E08) sees param 8 as
//   Extreme (the game's HandlingMode, so the race gets the extreme style from SelectCarScreen::SetSelectedCars) and turns
//   the debug flag on; Classic / Extreme turn it off.
// - Pause menu: PauseOptions::SetDrivingStyle (0x00170F08) cycles Classic -> Extreme -> Debug (right; left the other way)
//   through modern_mode::set_handling (the style still through the game's replay event, so replays keep it);
//   PauseOptions::DisplayDrivingStyle (0x00171158) shows Debug's text when the flag is on.
// - The release (H61): the same code but for addresses and offsets (game_tables): CarSelector::ScreenCallback 0x00197390
//   (not in its map; found by hand, the same switch), Player's DrivingStyle +0x22; its SetDrivingStyle also calls a new
//   function after DisplayDrivingStyle (0x00172260: two pause items' states by the number of players), done here too.
// - The label (hud_label.cpp) follows: it reads the same flag and style.

#include "audio/surround.hpp"
#include "lan_menu.hpp"
#include "save_file.hpp"
#include "advanced_options.hpp"
#include "pad_manage.hpp"
#include "settings_menu.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_mode.hpp"
#include "release_build.hpp"
#include "new_tracks.hpp"
#include "events.hpp"
#include "customize.hpp"
#include "frontend4.hpp"
#include "new_cars.hpp"
#include "becop_roles.hpp"
#include "lan_setup.hpp"
#include "ghost.hpp"
#include "players_menu.hpp"
#include "player_names.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cctype>
#include <cstdint>
#include <cstdio>

namespace native::handling_menu {

namespace {

constexpr std::uint32_t kDebugText = 0x7F0D0001;     // our language id for "Debug" (not one of the game's)
constexpr std::uint32_t kDebugString = game::DebugString;   // "Debug": the end of the executable's "TrackPathDebug"
constexpr std::uint32_t kClassicText = 0x0000BF9A, kExtremeText = 0x0000BFA4;
constexpr std::uint32_t kGetTranslatedString = game::GetTranslatedString, kSetLanguageID = game::FlailerTextChunk_SetLanguageID, kDisplayDrivingStyle = game::PauseOptions_DisplayDrivingStyle;
constexpr std::uint32_t kUpdateDrivingItems = game::PauseOptions_UpdateDrivingItems;  // the release only (0 on the beta)
constexpr std::uint32_t kPopupDismiss = 21, kPadLeft = 6;  // ScreenMessage POPUP_DISMISS, MENUITEM_PAD_LEFT
constexpr std::uint32_t kDebugParam = 8;                   // the popup's third button (the car selector uses 0..7)

std::uint32_t arg(const ps2::Cpu &c, int r) { return c.r[r].w[0]; }

void returns(ps2::Cpu &c, std::uint32_t v) { c.r[2].sd[0] = static_cast<std::int32_t>(v); }

// the game's text for a language id (its own GetTranslatedString; a NoUnwind call)
std::uint32_t translated(ps2::Cpu &c, std::uint32_t id) {
    const ps2::Cpu saved = c;
    ps2::NoUnwind hold;
    c.r[4].sd[0] = static_cast<std::int32_t>(id);
    ps2::call(c, kGetTranslatedString, 32);
    const std::uint32_t s = c.r[2].w[0];
    c = saved;
    return s;
}

// GetTranslatedString(int id)
bool get_translated_string(ps2::Cpu &c) {
    static bool asking = false;  // (our own question to the game's lookup below)
    if (asking) return false;
    if (native::save_file::words_of(arg(c, 4))) {  // H161: the memory card's screens speak of save slots
        asking = true;
        const std::uint32_t game_text = translated(c, arg(c, 4));
        asking = false;
        if (const std::uint32_t ours = native::save_file::words(arg(c, 4), game_text)) {
            returns(c, ours);
            return true;
        }
        returns(c, game_text);
        return true;
    }
    if (const std::uint32_t car_name = native::new_cars::text(c, arg(c, 4))) {  // H74: the new car's names (new_cars.cpp)
        returns(c, car_name);
        return true;
    }
    if (const std::uint32_t s1 = native::events::text(arg(c, 4))) {  // (M-102 / H102) the custom event S1's title / description
        returns(c, s1);
        return true;
    }
    if (const std::uint32_t mode = native::audio::menu_text(c, arg(c, 4))) {  // (native audio) the Audio Mode row's speaker layouts
        returns(c, mode);
        return true;
    }
    if (const std::uint32_t count = native::players_menu::text(c, arg(c, 4))) {  // (H109) Three / Four Player
        returns(c, count);
        return true;
    }
    if (const std::uint32_t names = native::player_names::text(c, arg(c, 4))) {  // (H164) the Player Names screen's page for players 3 / 4
        returns(c, names);
        return true;
    }
    if (const std::uint32_t ghost = native::ghost::text(c, arg(c, 4))) {  // the Ghost Car row of Free Run Setup
        returns(c, ghost);
        return true;
    }
    if (const std::uint32_t lan = native::lan_setup::text(c, arg(c, 4))) {  // LAN play: the host's rows of the race setup screen
        returns(c, lan);
        return true;
    }
    if (const std::uint32_t role = native::becop_roles::text(c, arg(c, 4))) {  // (H109) Be A Cop's Player n: Cop / Racer
        returns(c, role);
        return true;
    }
    if (const std::uint32_t track = native::new_tracks::text(arg(c, 4))) {  // (H111) a new track's name
        returns(c, track);
        return true;
    }
    if (const std::uint32_t ours = native::advanced::text(c, arg(c, 4))) {  // a row's advanced options: the panel's words and Help lines
        returns(c, ours);
        return true;
    }
    if (const std::uint32_t ours = native::settings_menu::text(arg(c, 4))) {  // (H155) the Graphics menu's words
        returns(c, ours);
        return true;
    }
    if (const std::uint32_t ours = native::pad_manage::text(arg(c, 4))) {  // the Controller page's Manage row
        returns(c, ours);
        return true;
    }
    if (const std::uint32_t ours = native::customize::text(arg(c, 4))) {  // H83: the Customize screen's words
        returns(c, ours);
        return true;
    }
    if (arg(c, 4) != kDebugText) return false;
    static bool cased = false;
    if (!cased) {  // the game's handling words in capitals? Then ours too (once)
        cased = true;
        bool lower = false, upper = false;
        const std::uint32_t classic = translated(c, kClassicText);
        for (std::uint32_t i = 0; classic && i < 32; ++i) {
            const char ch = guest::rd<char>(classic + i);
            if (!ch) break;
            lower = lower || std::islower(static_cast<unsigned char>(ch)), upper = upper || std::isupper(static_cast<unsigned char>(ch));
        }
        if (upper && !lower) {
            for (std::uint32_t i = 0; i < 5; ++i) ps2::st8(kDebugString + i, static_cast<std::uint8_t>("DEBUG"[i]));
            std::fprintf(stderr, "[handling] the menus write in capitals: DEBUG\n");
        }
    }
    returns(c, kDebugString);
    return true;
}

// FlailerScreenList::SummonPopup(FlailerScreenList*, PopupConfig*): the car selector's handling popup gets Debug
bool summon_popup(ps2::Cpu &c) {
    native::frontend4::summon_popup(c);  // (H109) players 3 / 4's car select popups on their own screens
    if (!native::modern_mode::on()) return false;
    const std::uint32_t pop = arg(c, 5);
    // PopupConfig: nButtons +0, Button1..3 +0x14 / 18 / 1C, Button1..3Param +0x20 / 24 / 28, StartButton +0x34
    if (!pop || guest::rd<std::int32_t>(pop) != 2 || guest::rd<std::uint32_t>(pop + 0x14) != kClassicText ||
        guest::rd<std::uint32_t>(pop + 0x18) != kExtremeText)
        return false;
    if (native::lan_menu::in_lan()) return false;  // (LAN play: the game's two - Debug is this machine's own, not the session's)
    if (native::release_build()) return false;     // (cut 3, RELEASE_CUTS.md: the release has the game's two)
    ps2::st32(pop, 3);
    ps2::st32(pop + 0x1C, kDebugText);
    ps2::st32(pop + 0x28, kDebugParam);
    if (native::modern_mode::debug_handling()) ps2::st32(pop + 0x34, 2);
    return false;  // the game's SummonPopup shows it
}

// CarSelector::ScreenCallback(CarSelector*, ScreenMessage, ScreenCallbackData*): Debug = Extreme + the flag
bool car_selector_callback(ps2::Cpu &c) {
    if (native::customize::car_selector(c)) return true;  // H83: L1, the Customize popup and its lists (customize.cpp)
    if (!native::modern_mode::on() || arg(c, 5) != kPopupDismiss || !arg(c, 6)) return false;
    const std::uint32_t data = arg(c, 6), param = guest::rd<std::uint32_t>(data + 8);  // ScreenCallbackData::Param
    if (param == kDebugParam) {
        ps2::st32(data + 8, 5);  // the game's Extreme (HM_EXTREME)
        native::modern_mode::set_debug_handling(true);
        std::fprintf(stderr, "[handling] car select: debug (extreme + tuning)\n");
    } else if (param == 4 || param == 5) {
        native::modern_mode::set_debug_handling(false);
    }
    return false;  // the game's callback goes on (its Extreme / Classic, the next screen)
}

// PauseOptions::SetDrivingStyle(PauseOptions*, ScreenMessage): three ways
bool set_driving_style(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return false;
    const std::uint32_t self = arg(c, 4), msg = arg(c, 5);
    const int now = native::modern_mode::handling();
    const int ways = native::release_build() ? 2 : 3;  // (cut 3: Classic / Extreme only in the release)
    const int next = msg == kPadLeft ? (now + ways - 1) % ways : (now + 1) % ways;
    native::modern_mode::set_handling(c, next);
    const ps2::Cpu saved = c;
    {
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(self);
        ps2::call(c, kDisplayDrivingStyle, 32);
        if constexpr (game::kRelease) {  // as the release's SetDrivingStyle: (this, the new style)
            c.r[4].sd[0] = static_cast<std::int32_t>(self);
            c.r[5].sd[0] = next == 0 ? 0 : 1;
            ps2::call(c, kUpdateDrivingItems, 32);
        }
    }
    c = saved;
    returns(c, 1);  // (bool true, as the game's)
    return true;
}

// PauseOptions::DisplayDrivingStyle(PauseOptions*): Debug's text when it is the handling
bool display_driving_style(ps2::Cpu &c) {
    if (!native::modern_mode::on() || !native::modern_mode::debug_handling()) return false;
    const std::uint32_t chunk = guest::rd<std::uint32_t>(arg(c, 4) + 0x70);  // PauseOptions::DrivingStyleTextChunk
    if (!chunk) return true;
    const ps2::Cpu saved = c;
    {
        ps2::NoUnwind hold;
        // FlailerTextChunk::SetLanguageID(this = a0, id = a1) in both builds (it starts with `move v1, a0`). H67: only v1 was
        // set here, so a0 stayed the PauseOptions and SetLanguageID wrote into it (+96 the id, +43 a 5): on the release the
        // pause menu then called through a string pointer and stopped (frame 13203 of the lead's Debug-handling run)
        c.r[4].sd[0] = static_cast<std::int32_t>(chunk);
        c.r[5].sd[0] = static_cast<std::int32_t>(kDebugText);
        ps2::call(c, kSetLanguageID, 32);
    }
    c = saved;
    return true;
}

}  // namespace

}  // namespace native::handling_menu

NFS_NATIVE(game::GetTranslatedString_hook, "GetTranslatedString", native::handling_menu::get_translated_string);
NFS_NATIVE(game::FlailerScreenList_SummonPopup_hook, "FlailerScreenList::SummonPopup", native::handling_menu::summon_popup);
NFS_NATIVE(game::CarSelector_ScreenCallback_hook, "CarSelector::ScreenCallback", native::handling_menu::car_selector_callback);
NFS_NATIVE(game::PauseOptions_SetDrivingStyle_hook, "PauseOptions::SetDrivingStyle", native::handling_menu::set_driving_style);
NFS_NATIVE(game::PauseOptions_DisplayDrivingStyle_hook, "PauseOptions::DisplayDrivingStyle", native::handling_menu::display_driving_style);
