#pragma once

// The MP3 player (the lead, 2026-12-22): the player's own songs from the MP3 folder beside the game, in name order, in place of
// the game's music; Modern mode only. In a race D-pad down plays the next song (of whichever music is on), held it switches
// between the game's music and the player's songs; the game's song splash shows every change. The songs' Play Status is set
// on the EA TRAX page (its "MP3 Player" type). native/rust_assets/src/mp3.rs plays them in the jukebox's voices.

#include <cstdint>
#include <string>
#include <vector>

namespace ps2 { struct Cpu; }

namespace native::mp3_player {

// once a game frame (port/render_window.cpp): the pad in a race, the song's end, the jukebox's voice
void tick(ps2::Cpu &c);

// the EA TRAX page's "MP3 Player" type (settings_menu.cpp): the songs found (scanned again when asked), each one's status
// (the game's six: 0 none, 1 races, 2 Hot Pursuit, 3 the menus, 4 menus and races, 5 everywhere; 0 until
// set, kept between starts by the file's name)
struct Song {
    std::string path, title, artist, album, genre;
    int status = 0;
};
std::vector<Song> &songs(bool rescan = false);
void set_status(std::size_t song, int status);
// the EA TRAX page: each of its ticks (its previews are the game's there), and its MP3 Player type's preview of a song (-1: none,
// the jukebox stopped as when the game's list is left upwards)
void page_tick();
void preview(ps2::Cpu &c, int song);
// a song of the player's plays now (the page shows it as the one playing)
int playing();

}  // namespace native::mp3_player
