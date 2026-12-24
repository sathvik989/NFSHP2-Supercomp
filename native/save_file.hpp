// The port's own save file (H161, SAVE_SYSTEM_PLAN.md; save_file.cpp): four slots, saves/profile<1..4>.nfsave. The game's own save (its Fred, unchanged) is in it,
// and in Modern what that has no room for - paints, rims, our events, the new tracks' records, the car select's order: kept in memory, written WHEN THE
// GAME SAVES (the lead). The game's memory-card screens are as they were; the card behind them is the slot.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace native::save_file {

using Bytes = std::vector<std::uint8_t>;

// a feature's part of the save. tag: four letters, the chunk's name. make (game thread, at the game's save): what is to be kept now; nothing: not touched
// this session, the file's own stays. restore (game thread, the game has loaded a save): drop what is in memory, take it from saved() again.
// Returns true, for a static initialiser
bool feature(const char *tag, std::function<std::optional<Bytes>()> make, std::function<void()> restore);

// a chunk of the save in use; else the old file beside the memory card (<card><side>: before H161, never written any more); else nothing
std::optional<Bytes> saved(const char *tag, const char *side);

std::string folder_path();  // where the slots are kept
bool on();   // the slots stand in for the memory card
int slot();  // 1 .. 4
void set_slot(int n);  // another slot: nothing is loaded by it, and nothing saved into it by itself until the player loads or saves there
bool filled(int n);    // the slot holds a save

// with the game's Autosave on: save now, when something changed since the last save and no race is on (why: for the log). Game thread
void autosave(const char *why);

// Autosave is on and a race is over: the key turns from the finish on, through the results, the loading and the first seconds of the main menu (or until
// the next race has started): the lead, 2026-12-18. Read by the picture's thread, each picture
bool key_held();

// the memory-card screens' words for the save slots (Modern, the slots on): this id is one of them; ours for it, given the game's own text (0: the
// game's is not the English one: as it is)
bool words_of(std::uint32_t id);
std::uint32_t words(std::uint32_t id, std::uint32_t game_text);

void options_opened();  // (settings_menu.cpp: the Options screen is there; leaving it is a moment to save)

// the save being loaded (Fred's bytes before the game takes them): its address in the game's memory, for a feature's restore; 0 outside one
std::uint32_t loading_fred();

// --- the container, apart from the game (scripts/save_file_test.cpp) ---
struct Contents {
    std::map<std::string, Bytes> chunks;  // by tag; ones this build does not know are kept as they are
};
Bytes pack(const Contents &c);
bool unpack(const Bytes &file, Contents &c, std::string *why);
// the newest good one of path, path.bak1 .. 3 (a damaged path is moved aside as .damaged when a backup stands in for it); from: which one
bool read_best(const std::string &path, Contents &c, std::string *from);
// whole or not at all: path.tmp, on the disk, then renamed over path; the one before becomes .bak1, and so on to .bak3
bool write_safely(const std::string &path, const Contents &c, std::string *why);

}  // namespace native::save_file
