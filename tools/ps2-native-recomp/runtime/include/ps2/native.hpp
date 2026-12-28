#pragma once

#include <string>

// Native replacements for game functions. eerecomp --hooks FILE makes each listed function entry call native_hook()
// first; a handler registered for that address runs in place of the translated code when it returns true (the call
// then returns to $ra), or lets the translated code run when it returns false.
//
// Handlers live with the game port (CMake PS2_NATIVE_DIR) and register themselves:
//     static bool render(ps2::Cpu &c) { ...; return true; }
//     PS2_NATIVE(0x0010E048u, "eModel::Render", render);
// PS2_NATIVE_OFF=all or a comma-separated list of hex addresses or names turns handlers off for comparisons.

#include "ps2/cpu.hpp"

#include <cstdint>

namespace ps2 {

using NativeHandler = bool (*)(Cpu &c);

bool register_native(std::uint32_t pc, const char *name, NativeHandler handler);

// The debug mode's number keys (host/window.cpp, NFS_DEBUG=1): bit n set = key n pressed since the last take; the game
// port takes them at a safe point of its tick (native/debug_mode.cpp).
std::uint32_t debug_keys_take();
// Modern mode's controller commands (host/window.cpp, NFS_MODE=modern): bit 0 = D-pad down (switch the handling); bit 1 = F6 (the fog, any mode)
std::uint32_t modern_keys_take();
// In a race (the game port says so every tick: a player with a car): the D-pad commands (screenshot, handling) are taken
// only then, so the D-pad keeps moving through the menus
void set_in_race(bool in_race);
bool in_race();
// (2026-12-24) driving: in a race with no pause menu up - the keyboard's race layout (host/keymap.cpp race_defaults)
void set_driving(bool driving);
bool driving();
// (2026-12-27, GitHub issue 2: "pressing enter in escape menu acts as return button") a race's pause / post-race menu is up: Enter
// presses only Cross there (choose), not Start too (resume) - the menus' layout keeps Start on Enter for "Press Start" (the lead, 2026-12-24)
void set_race_menu(bool race_menu);
bool race_menu();
// (2026-12-24, the button icons: native/button_icons.cpp) the device the player last touched: 0 the keyboard (or the mouse),
// 1 an Xbox-style pad (and any pad not PlayStation), 2 a PlayStation pad; and the key on a pad button in the layout in force
// (keymap's Action order: 0..3 D-pad up / down / left / right, 12 Cross, 13 Circle, 14 Square, 15 Triangle, 16 L1, 17 R1,
// 18 L2, 19 R2, 20 L3, 21 R3, 22 Start, 23 Select): its SDL name ("W", "Return", "Left Shift"), "" with none; the number
// changes when keys.ini is read again (the device and driving: input_device / driving)
int input_device();
std::string key_name_for(int action, bool race);  // (race: the [race] layout's key, else the menus')
unsigned input_generation();
// The track editor (host/window.cpp: F4 in a race, Modern mode; native/track_editor.cpp): on while editing; the game port
// turns it off when the race is gone. edit_pad: the first controller's state while editing (the game sees nothing then):
// bits 0-15 the buttons (as set_pad_buttons), 16-23 left x, 24-31 left y, 32-39 right x, 40-47 right y (0x80 centred)
bool edit_mode();
void set_edit_mode(bool on);
// the track editor's session: the main menu's Track Editor started its race (the game port sets it; back at the main menu
// it clears it). Only then is the keyboard off (F4, F9, F11 stay) and F4 the editor's (the lead, 2026-11-17)
bool editor_session();
void set_editor_session(bool on);
std::uint64_t edit_pad();
// the first controller's buttons as the host reads them (the pad bits: Select 0, Start 3, Up 4, Right 5, Down 6, Left 7,
// L2 8, R2 9, L1 10, R1 11, Triangle 12, Circle 13, Cross 14, Square 15); set_pad_capture(true): the game sees that pad
// with nothing pressed (native/tuning_panel.cpp)
std::uint16_t host_buttons();
// the first controller's PS / Xbox / Guide button, which the PS2 pad has not (SDL's GUIDE; photo mode's ray tracing on / off, 2026-12-25).
// The system may keep it for itself (Steam, the Windows Game Bar, macOS's Launchpad, always the PS5's own): false there
bool host_ps_button();
void set_pad_capture(bool on, std::uint16_t pass = 0);  // pass: buttons that still do what they do (Select, R1: the studio's camera, H159)
// The free camera (H119, native/photo_mode.cpp): F3 pressed since the last take (photo mode, a test key); the debug free cam
// (F10: on while the keyboard and mouse fly it; the game port turns it off when the race is gone) and its keys: W S along,
// D A across, E Q up / down (each -1, 0, 1), shift faster, the mouse's counts since the last take, F (follow) since the last
// take. Nothing outside a window.
bool photo_key_take();
bool free_cam_mode();
void set_free_cam_mode(bool on);
struct FreeCamInput {
    int forward = 0, right = 0, up = 0;
    bool fast = false;
    int mouse_x = 0, mouse_y = 0;
    bool follow = false;
};
FreeCamInput free_cam_input();
bool native_enabled(std::uint32_t pc);

// A native handler that runs game code through ps2::call cannot be resumed half way, but the generated code unwinds to
// the top whenever an interrupt is due (or a thread switch, a state save): ps2::call would come back with the callee
// unfinished, and the runtime would later resume it and "return" into the game's code at the $ra the handler set. While
// a NoUnwind is alive, preempt() runs the due events (they raise their interrupts on time) but does not unwind: the
// interrupts are taken at the first preemption check after the handler is done. Nesting is fine.
struct NoUnwind {
    NoUnwind();
    ~NoUnwind();
    NoUnwind(const NoUnwind &) = delete;
    NoUnwind &operator=(const NoUnwind &) = delete;
};
bool unwinding_held();
std::uint64_t unwinds_held();
void note_unwind_held();  // how many times preempt() would have unwound while held (each a resume the handler avoided)

}

#define PS2_NATIVE_CAT2(a, b) a##b
#define PS2_NATIVE_CAT(a, b) PS2_NATIVE_CAT2(a, b)
#define PS2_NATIVE(pc, name, handler) \
    static const bool PS2_NATIVE_CAT(ps2_native_registered_, __LINE__) = ::ps2::register_native((pc), (name), (handler))
