// H48a / H48c (MODERN_MODE_PLAN step 4): more main memory and the raised limits (Modern mode, 128 MB).
#pragma once

#include <cstdint>

namespace native::modern_memory {

// The reserve: 1 MB below the stack's area at the top of 128 MB, kept out of the game's heap (GetPS2HeapSize hook), for
// the tables moved out of the game's fixed arrays; its first halfword is the toggles' switch (native/toggles.txt).
inline constexpr std::uint32_t kReserve = 0x07E00000u, kReserveSize = 1u << 20;
inline constexpr std::uint32_t kLimitsFlag = kReserve, kLimitsMagic = 0x4D44u;  // "MD"
// widescreen.cpp (the lead 2026-12-23, after the PCSX2 widescreen patch): CreateViewMatricies' culling width capped at the 4:3
// picture (min(w x ClipVolumeScaleX, w x 0.5)); while this halfword is "WS" its toggle takes ClipVolumeScaleX for both
inline constexpr std::uint32_t kWideCullFlag = kReserve + 0x10u, kWideCullMagic = 0x5753u;  // "WS"
inline constexpr std::uint32_t kDriverTable = kReserve + 0x100u, kDriverTableEntries = 64;  // DriverInfo (0x18 bytes) x 64
// (+0x1000 .. +0x5000 are the players' tables, players.hpp: H109; the editor's two blocks sat in them after the merge and
// the menu's text ran over players 3 / 4's rumblers - 2026-11-23, the lead's crash at the main menu: tRumbler::Update)
inline constexpr std::uint32_t kEditorMarkers = kReserve + 0x5000u, kEditorMarkersSize = 0x400u;  // track_editor.cpp: the race's TrackPositionMarkers
inline constexpr std::uint32_t kMenuObjects = kReserve + 0x5400u, kMenuObjectsSize = 0x600u;  // track_editor_menu.cpp: the main menu's 4th and 5th items
// trigger_controls.cpp: the input table (ScannerConfig, 0x24 x 254) with the beta's trigger configurations; the game's
// holds 230 and the joystick configurations' table follows it
inline constexpr std::uint32_t kScannerTable = kReserve + 0x5A00u, kScannerTableRows = 254u;
static_assert(kMenuObjects + kMenuObjectsSize <= kScannerTable);
// track_editor_menu.cpp: the main menu's 6th item (H159: STUDIO came in under TRACK EDITOR), past settings_menu.cpp's block at +0x40000
inline constexpr std::uint32_t kMenuObjects6 = kReserve + 0x42000u, kMenuObjects6Size = 0x300u;
// save_file.cpp (H161): the memory-card screens' English words for the save slots (GetTranslatedString), 0x40 a line... at most 0xC0 each
inline constexpr std::uint32_t kSaveTexts = kReserve + 0x44000u, kSaveTextsSize = 0x1000u;
inline constexpr std::uint32_t kAudioTexts = kReserve + 0x45000u, kAudioTextsSize = 0x100u;  // audio/audio_menu.cpp: the Audio Mode row's words
inline constexpr std::uint32_t kEventDescription = kReserve + 0x45200u, kEventDescriptionSize = 0x200u;  // events.cpp: the shown event's description (the game's own buffer for it: 0x200)
inline constexpr std::uint32_t kAdvanced = kReserve + 0x46000u, kAdvancedSize = 0x1000u;  // advanced_options.cpp: the panel's words and Help lines
// track_editor_menu.cpp: the Extras page's "Locked" panel (the car select's, copied: 13 objects of 0x100)
inline constexpr std::uint32_t kLockObjects = kReserve + 0x47000u, kLockObjectsSize = 0x1000u;
inline constexpr std::uint32_t kTrackLockObjects = kReserve + 0x4D000u, kTrackLockObjectsSize = 0x1000u;  // track_editor_menu.cpp: the track select's Locked panel (Palm City Night without ray tracing)
inline constexpr std::uint32_t kLanMenuObjects = kReserve + 0x48000u, kLanMenuObjectsSize = 0x800u;  // lan_menu.cpp: the LAN Play row of the Hot Pursuit / World Racing menus (a text, its mask, a bar; twice)
// player_names.cpp: the Player Names screen's rows for players 3 / 4 (ten texts), its words (was +0x48800, 0x400: one row)
inline constexpr std::uint32_t kPlayerNames = kReserve + 0x4B000u, kPlayerNamesSize = 0x1000u;
// scroll_list.cpp: the game's scrolling menu lists on screens of ours: 8 x 0x200 (the list 0x38, the arrows and the clip region 3 x 0x90)
inline constexpr std::uint32_t kScrollLists = kReserve + 0x4C000u, kScrollListsSize = 0x1000u;
static_assert(kPlayerNames + kPlayerNamesSize <= kScrollLists && kScrollLists + kScrollListsSize <= kReserve + 0x60000u);
inline constexpr std::uint32_t kLanTexts = kReserve + 0x49000u, kLanTextsSize = 0x1000u;  // lan_setup.cpp: the host's rows in the race setup screen (their values, their words)
static_assert(kLanMenuObjects + kLanMenuObjectsSize <= kLanTexts);
inline constexpr std::uint32_t kStreamNames = kReserve + 0x4A000u, kStreamNamesSize = 0x200u, kStreamScratch = kReserve + 0x4A200u;  // (+0x200: 0x40 of scratch; +0x400: 16 x 0x40, the other devices' roadblock barrel sets)  // lan_stream.cpp: the other players' names (16 x 32), DriverInfo::GetName's answer
// events.cpp (2026-12-22): the Hot Pursuit tree's copy with its new events (0x6000) and their states (0x400)
inline constexpr std::uint32_t kHpEvents = kReserve + 0x50000u, kHpEventsSize = 0x7000u;
inline constexpr std::uint32_t kGhost = kReserve + 0x60000u, kGhostSize = 0x1000u;  // ghost.cpp: the Ghost Car row's value and words, the ghost's pedals
inline constexpr std::uint32_t kPadManage = kReserve + 0x62000u, kPadManageSize = 0x600u;  // pad_manage.cpp: the Controller page's Manage row (5 objects, its words); (+0x61000: mp3_player.cpp's texts)
inline constexpr std::uint32_t kScratch = kReserve + 0x8000u, kScratchSize = 0x1000u;  // guest objects for our calls of game code
// photo_mode.cpp (H119): the pause menu's PHOTO MODE item, a text (0x100) and a stripe (0x90), between the input table's
// end (+0x7DB8) and the scratch
inline constexpr std::uint32_t kPhotoObjects = kReserve + 0x7E00u, kPhotoObjectsSize = 0x200u;
static_assert(kScannerTable + kScannerTableRows * 0x24u <= kPhotoObjects && kPhotoObjects + kPhotoObjectsSize <= kScratch);
static_assert(kScannerTable + kScannerTableRows * 0x24u <= kScratch);
inline constexpr std::uint32_t kTrackNames = kReserve + 0xFF00u, kTrackNamesSize = 0x100u;  // new_tracks.cpp: a new track's name text (GetTranslatedString)
// night.cpp: the street lamps' glows, eLightFlare records (0x50 bytes) linked into the track's flare pack
inline constexpr std::uint32_t kNightFlares = kReserve + 0x20000u, kNightFlaresCount = 256;
static_assert(kNightFlares + kNightFlaresCount * 0x50u <= kReserve + 0x40000u);  // (+0x30000 .. +0x38000 was the new tracks' records: now kRecords)
// Above the reserve, below the stack's 16 KB at the top: the game's heap ends ~2 MB under the top (GetPS2HeapSize hook),
// so this is ours too: the new cars' tables (H74, new_cars.cpp; 512 KB since 2026-11-10: room for 64 new car types, the
// lead plans ~50 more cars; it ends at 0x07F80000, the stack's 16 KB and the kernel's 4 KB are at the top)
inline constexpr std::uint32_t kNewCars = kReserve + kReserveSize, kNewCarsSize = 0x80000u;
// records.cpp: Modern's best times, 28 layouts x 7 classes x 2 directions x (10 lap counts + the lap) x 5 places x 8 bytes
inline constexpr std::uint32_t kRecords = kNewCars + kNewCarsSize, kRecordsSize = 0x2B000u;
static_assert(kRecords + kRecordsSize <= 0x07FF0000u);  // (the stack and the kernel above)

bool limits_on();  // Modern mode with 128 MB

}  // namespace native::modern_memory
