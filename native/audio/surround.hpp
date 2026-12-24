#pragma once

// (native audio S5, NATIVE_AUDIO/core.md section 8) the surround output: NFS_AUDIO_LAYOUT=stereo|5.1|7.1|7.1.4|9.1w,
// NFS_AUDIO_SURROUND=objects|upmix, NFS_AUDIO_SURROUND_DUMP=<dir> (audio/surround.cpp). Output only.

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::audio {

void surround_frame();  // once a displayed frame (render_hooks.cpp), the game thread: the game's placement of its voices
void set_layout(const char *layout);  // the speaker layout from now on (NFS_AUDIO_LAYOUT's values; "stereo": none), the device reopened
void menu_frame();  // (audio_menu.cpp) once a frame, from surround_frame
std::uint32_t menu_text(ps2::Cpu &c, std::uint32_t id);  // (audio_menu.cpp) the Audio Mode row's words for our language ids, else 0
bool music_surround();             // (audio_menu.cpp) the Audio Mode row's advanced option Music Surround (default on)
void set_music_surround(bool on);  // (audio_menu.cpp) chosen in the menu: live, kept in the <card>.audio file
int surround_layout();             // (audio_menu.cpp) 0 stereo (the game's own modes), else a speaker layout
void set_music_spread(bool on);    // the songs through the decoder into the surrounds (on) or plain front left / right

}  // namespace native::audio
