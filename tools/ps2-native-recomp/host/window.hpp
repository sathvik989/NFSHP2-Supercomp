#pragma once

#include <functional>
#include <string>

bool open_window(bool fullscreen);
int run_window(const std::function<int()> &emulate);
// reads SDL's events, the keyboard and the game controllers into the console's two controller ports (once a frame in a window
// run); host/pad_test.cpp calls it without a window
void poll_input();
// (2026-12-27) a message box that needs no window of ours (SDL's own; the PS5: the log only)
void show_message_box(const std::string &title, const std::string &text);
