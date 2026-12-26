#pragma once

// The start window (host/launcher.cpp; BUG_REPORTER_LAUNCHER_PLAN.md A).

#include <filesystem>

namespace launcher {

// shown for the installed game, unless this is the program the window started (PS2_LAUNCHED=1) or PS2_NO_LAUNCHER=1; PS2_LAUNCHER=1
// shows it anywhere (tests)
bool wanted(bool installed_game);
// the window; returns 0 (Quit: the program ends) or 1 (no window could be opened: the game starts as it is). Play never returns: the
// program starts again with the chosen switches
int run(int argc, char **argv, const std::filesystem::path &saves);

}  // namespace launcher
