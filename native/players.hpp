#pragma once

// (H109, SPLIT_SCREEN_PLAN.md) the native player system: the game's player tables, moved for N players. In Modern mode with
// 128 MB (the raised limits' switch, modern_memory.hpp kLimitsFlag) the game's gp accesses to Player::pPlayersByNumber[2] /
// pPlayersByIndex[2] use their copies here (eerecomp --remaps: native/remaps.txt, remaps_nfshp2release.txt), with room for
// kMaxPlayers; Original uses the game's own. Native code reads the tables through these, never the game's addresses.

#include "game/game.hpp"
#include "modern_memory.hpp"

#include "ps2/memory.hpp"

#include <cstdint>
#include <string>

namespace native::players {

inline constexpr int kMaxPlayers = 4;
inline constexpr std::uint32_t kByNumber = native::modern_memory::kReserve + 0x1000u;  // Player *[kMaxPlayers]
inline constexpr std::uint32_t kByIndex = kByNumber + 0x10u;                           // Player *[kMaxPlayers]
static_assert(kByIndex + 4u * kMaxPlayers <= native::modern_memory::kReserve + 0x2000u);

// (phase 1) per-player data the game keeps in two-player arrays inside bigger structures (RaceParameters PlayerSettings[2]
// +0x28C, PlayerStartPosition[2] +0x3C; Fred FrontendPlayers[2]): players 0 / 1 stay in the game's arrays (Original
// and the save unchanged), players 2 / 3 in these side tables, read by the ported player code (phase 3)
inline constexpr std::uint32_t kSettingsSize = 0x30u;                                        // cPlayerSettings
inline constexpr std::uint32_t kExtraSettings = kByIndex + 0x10u;                             // cPlayerSettings[2]: players 2, 3
inline constexpr std::uint32_t kExtraStart = kExtraSettings + 2u * kSettingsSize;            // signed char[2]: their grid places
static_assert(kExtraStart + 2u <= native::modern_memory::kReserve + 0x2000u);

// (phase 3a, joysticks.cpp) the game's joystick system for kMaxPlayers ports: CurrentJoystickTypes[2] -> [4] (eerecomp
// --remaps), ports 2 / 3's Joystick objects (0xCC each) and their JoyData buffers (2 a port), our state (ready mark, sample
// selector)
inline constexpr std::uint32_t kJoyTypes = kExtraStart + 4u;                                 // unsigned char[kMaxPlayers]
inline constexpr std::uint32_t kJoyState = kJoyTypes + 4u;                                   // uint32 ready, selector
inline constexpr std::uint32_t kMenuLoopCounters = kJoyState + 8u;  // FlailerScreenList::JoyHandler's LastLoopCounterByPort[kMaxPlayers] (--remaps)
inline constexpr std::uint32_t kJoysticks = native::modern_memory::kReserve + 0x1100u;       // Joystick[2]: ports 2, 3
inline constexpr std::uint32_t kJoyData = kJoysticks + 2u * 0xCCu + 8u;                       // JoyData (0x54, 0x60 apart)[2][2]
static_assert(kMenuLoopCounters + 4u * kMaxPlayers <= kJoysticks && kJoyData % 4u == 0u);
static_assert(kJoyData + 4u * 0x60u <= native::modern_memory::kReserve + 0x2000u);
// (rumble4.cpp) players 2 / 3's rumblers (PortRumblers[2][2], tRumbler 0x14: 0x28 a port) and camera shakers
// (CameraShakers[2], tShaker 0x20, vShake read with lqc2: 16-aligned), their ready mark
inline constexpr std::uint32_t kRumblers = native::modern_memory::kReserve + 0x1440u;
inline constexpr std::uint32_t kShakers = kRumblers + 2u * 0x28u;
inline constexpr std::uint32_t kRumbleReady = kShakers + 2u * 0x20u;
static_assert(kJoyData + 4u * 0x60u <= kRumblers && kShakers % 16u == 0u && kRumbleReady + 4u <= native::modern_memory::kReserve + 0x2000u);
// (phase 4, views4.cpp) players 3 / 4's views (eView 0x80: ids 10 / 11) and cameras (Camera 0x1D0, 16-aligned), the
// render targets 4 / 5 and views 1 / 2's pRenderTarget1 as they were before 3-4 players took them, our state
inline constexpr std::uint32_t kViews = native::modern_memory::kReserve + 0x2000u;       // eView[2]
inline constexpr std::uint32_t kCameras = kViews + 2u * 0x80u;                          // Camera[2]
inline constexpr std::uint32_t kSavedTargets = kCameras + 2u * 0x1D0u;                  // eRenderTarget[2] (0xB0)
inline constexpr std::uint32_t kSavedTarget1 = kSavedTargets + 2u * 0xB0u;              // uint32[2]: views 1 / 2's
inline constexpr std::uint32_t kViewsState = kSavedTarget1 + 8u;                        // uint32 ready, active
inline constexpr std::uint32_t kFogPalettes = native::modern_memory::kReserve + 0x2800u;  // uint32[2][256]: views 10 / 11's fog
// (phase 5, hud4.cpp) players 3 / 4's HUD screens: copies of players 1 / 2's chunk groups (13 / 11.5 KB) in the game's heap;
// here bMalloc's names ("HUD3", "HUD4") and the copies' blocks
inline constexpr std::uint32_t kHudNames = native::modern_memory::kReserve + 0x3000u;  // char[2][8]
inline constexpr std::uint32_t kHudBlocks = kHudNames + 0x10u;                         // uint32[2]
static_assert(kHudBlocks + 8u <= native::modern_memory::kScratch);
inline constexpr std::uint32_t kMarkerColour4 = kHudBlocks + 0x10u;   // TrackMapMarkerColour (RGB): player 4's map marker
inline constexpr std::uint32_t kPositionColours = kHudBlocks + 0x20u;  // bVector4[2] (16-aligned): players 3 / 4's position text
// (hud4.cpp text_colours) players 1..4's text colours on the race's start / end screens in Modern: the game's
// lui / addiu pairs that load PlayerTextColors (bVector4[2]) in the five screens that index it by player number are
// switched to this copy with room for 4 (native/toggles_release_manual.txt) while the halfword kTextColoursFlag is
// kLimitsMagic; hud4.cpp's kTextColour table: 1 orange (the game's), 2 blue, 3 green, 4 red
inline constexpr std::uint32_t kTextColours = kHudBlocks + 0x40u;      // bVector4[kMaxPlayers] (16-aligned: lqc2)
inline constexpr std::uint32_t kTextColoursFlag = kTextColours + 0x40u;  // uint16: kLimitsMagic = switched on
// (2026-12-19) Be A Cop with 3-4 players, player 2 a cop: its own copy of the top (cop) HUD screen, "HUD2" (hud4.cpp)
inline constexpr std::uint32_t kPositionColour2 = kHudBlocks + 0x90u;  // bVector4 (16-aligned): its position text
inline constexpr std::uint32_t kHudName2 = kHudBlocks + 0xA0u;         // char[8]
inline constexpr std::uint32_t kHudBlock2 = kHudBlocks + 0xA8u;        // uint32
static_assert(kPositionColour2 % 16u == 0u && kPositionColour2 >= kTextColoursFlag + 2u && kHudBlock2 + 4u <= native::modern_memory::kReserve + 0x3100u);
static_assert(kTextColours % 16u == 0u && kTextColoursFlag + 2u <= native::modern_memory::kReserve + 0x3100u);
static_assert(kCameras % 16u == 0u && kViewsState + 8u <= kFogPalettes && kFogPalettes + 0x800u <= native::modern_memory::kReserve + 0x3000u);

// (phase 6, frontend4.cpp) players 3 / 4's FrontendPlayerInfo (0x6D0 each: Fred.FrontendPlayers[2] holds players 1 / 2)
// and the car select's state (ready mark, round)
inline constexpr std::uint32_t kFrontendInfoSize = 0x6D0u;
inline constexpr std::uint32_t kFrontendPlayers = native::modern_memory::kReserve + 0x3100u;  // FrontendPlayerInfo[2]
inline constexpr std::uint32_t kFrontendState = kFrontendPlayers + 2u * kFrontendInfoSize;    // uint32 ready, round
// (frontend4.cpp) the 4-way car select: bMalloc's names ("CAR3", "CAR4": players 3 / 4's screen copies; "CARSEL"), the
// copies' heap blocks, the VisibleCarSet (0x14) a selector is made from
inline constexpr std::uint32_t kCarSelectNames = kFrontendState + 8u;     // char[5][8]: screens 3 / 4, "CARSEL", popups 3 / 4
inline constexpr std::uint32_t kCarSelectBlocks = kCarSelectNames + 40u;  // uint32[4]: screens 3 / 4, popups 3 / 4
inline constexpr std::uint32_t kCarSelectSet = kCarSelectBlocks + 16u;    // VisibleCarSet
static_assert(kCarSelectSet + 0x14u <= native::modern_memory::kScratch);
// (players_menu.cpp) the player count's words for 3 / 4 ("Three Player", "Four Player": char[2][0x20])
inline constexpr std::uint32_t kPlayerWords = native::modern_memory::kReserve + 0x4000u;
static_assert(kCarSelectSet + 0x14u <= kPlayerWords && kPlayerWords + 0x40u <= native::modern_memory::kScratch);
static_assert(kPlayerWords + 0x40u <= native::modern_memory::kEditorMarkers);  // (the track editor's blocks follow)

// the players wanted in a race (NFS_PLAYERS=3|4; 0: the game's own two at most)
int wanted_players();
// (LAN play, lan_menu.cpp) the players of the session's race: 3 / 4 as NFS_PLAYERS, 0: none (the game's own / the front end's choice)
void set_lan_players(int n);
// the driver of player n (2, 3) in this race's driver table: its own, else the first AI racer made human driver n
// (numbered n, a player's skill, DRIVER_TYPE_PLAYER); 0 when none is left
std::uint32_t player_driver(int n);

// (H164, player_names.cpp) a player of this machine by name, 0 .. 3: players 1 / 2's from the game's own profile (Fred.FrontendPlayers[n]'s
// PlayerName: Options -> Player Names), players 3 / 4's ours (the same screen's second page; kept in the port's save, part NAMS). Never empty:
// the game's default form ("Player3") when none was given
std::string name_of(int local_player);
// player n's (2, 3) own name and gender written into a cPlayerSettings (the race's: players.cpp)
void put_name(int n, std::uint32_t settings);

// player n's cPlayerSettings (TheRaceParameters' for 0 / 1, the side table's for 2 / 3)
inline std::uint32_t settings(int n) {
    return n < 2 ? game::TheRaceParameters + 0x28Cu + static_cast<std::uint32_t>(n) * kSettingsSize
                 : kExtraSettings + static_cast<std::uint32_t>(n - 2) * kSettingsSize;
}
// the address of player n's start position (signed char)
inline std::uint32_t start_position(int n) {
    return n < 2 ? game::TheRaceParameters + 0x3Cu + static_cast<std::uint32_t>(n) : kExtraStart + static_cast<std::uint32_t>(n - 2);
}

// the tables are the moved copies now (the switch is set at boot, before any player exists)
inline bool moved() { return ps2::ld16(native::modern_memory::kLimitsFlag) == native::modern_memory::kLimitsMagic; }
// Player *Player::pPlayersByNumber[] / pPlayersByIndex[]: the table in use
inline std::uint32_t by_number() { return moved() ? kByNumber : game::Player_pPlayersByNumber; }
inline std::uint32_t by_index() { return moved() ? kByIndex : game::Player_pPlayersByIndex; }

}  // namespace native::players
