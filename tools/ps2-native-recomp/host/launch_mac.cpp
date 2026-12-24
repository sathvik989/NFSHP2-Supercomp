// macOS: what host/launch_win.cpp does on Windows - the Graphics menu's settings (settings.ini) set as switches before any initialiser
// reads one: beside the memory card (--memcard), else in the run folder; only for a game in a window. What the environment already sets
// wins. Mach-O has no initialiser priorities across files: they run in link order, so this file is ps2run's FIRST source (CMakeLists.txt).

#include "ps2/os.hpp"
#include "installed.hpp"

#include <crt_externs.h>
#include <pthread.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

__attribute__((constructor(101))) void settings_first() {
    const int n = *_NSGetArgc();
    char **const words = *_NSGetArgv();
    bool window = false;
    std::string card;
    for (int i = 1; i < n; ++i) {
        if (std::strcmp(words[i], "--window") == 0 || std::strcmp(words[i], "--fullscreen") == 0) window = true;
        if (std::strcmp(words[i], "--memcard") == 0 && i + 1 < n) card = words[i + 1];
    }
    // the installed game started from its own program (host/installed.hpp): main() takes the same command; its folder the run folder
    // (Finder starts an app in /)
    std::vector<std::string> own;
    std::filesystem::path folder;
    if (!window && installed::command(std::vector<std::string>(words, words + n), own, &folder)) {
        std::error_code error;
        std::filesystem::current_path(folder, error);
        window = true;
        card = (folder / "Saves" / "memcard.ps2").string();
    }
    if (!window) return;
    if (!std::getenv("NFS_SETTINGS_FILE")) setenv("NFS_SETTINGS_FILE", (std::filesystem::path(card).parent_path() / "settings.ini").c_str(), 1);
    std::FILE *const f = std::fopen(std::getenv("NFS_SETTINGS_FILE"), "r");
    if (!f) return;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        line[std::strcspn(line, "\r\n")] = 0;
        char *const eq = std::strchr(line, '=');
        if (!eq || (std::strncmp(line, "NFS_", 4) != 0 && std::strncmp(line, "PS2_", 4) != 0)) continue;
        *eq = 0;
        setenv(line, eq + 1, 0);
    }
    std::fclose(f);
}

}  // namespace

// Weakly referenced elsewhere and absent here: Mach-O's linker wants a definition (a build with profile counters brings its own)
extern "C" __attribute__((weak)) int __llvm_profile_write_file(void) { return 0; }
extern "C" int ps2_flight_thread_id() {
    std::uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return static_cast<int>(id);
}
