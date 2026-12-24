// Windows: the game's Graphics menu's settings (settings.ini) set as switches before any initialiser reads one, as host/launch.cpp does on
// Linux (pc_settings there): beside the memory card (--memcard), else in the run folder; only for a game in a window. What the
// environment already sets wins. The path is kept for the menu's saving (NFS_SETTINGS_FILE).

#include "ps2/os.hpp"
#include "installed.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>

namespace {

__attribute__((constructor(101))) void settings_first() {
    int n = 0;
    wchar_t **const words = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!words) return;
    bool window = false;
    std::wstring card;
    for (int i = 1; i < n; ++i) {
        if (std::wcscmp(words[i], L"--window") == 0 || std::wcscmp(words[i], L"--fullscreen") == 0) window = true;
        if (std::wcscmp(words[i], L"--memcard") == 0 && i + 1 < n) card = words[i + 1];
    }
    std::vector<std::string> given;
    for (int i = 0; i < n; ++i) given.push_back(ps2::os::utf8(words[i]));
    LocalFree(words);
    // the installed game started from its own program (host/installed.hpp): main() takes the same command; its folder the run folder
    std::vector<std::string> own;
    std::filesystem::path folder;
    if (!window && installed::command(given, own, &folder)) {
        std::error_code error;
        std::filesystem::current_path(folder, error);
        window = true;
        card = (folder / L"Saves" / L"memcard.ps2").wstring();
    }
    if (!window) return;
    if (ps2::os::env("NFS_SETTINGS_FILE").empty()) ps2::os::set_env("NFS_SETTINGS_FILE", ps2::os::utf8(std::filesystem::path(card).parent_path() / L"settings.ini"));
    std::FILE *const f = ps2::os::open(ps2::os::env("NFS_SETTINGS_FILE"), "r");
    if (!f) return;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        line[std::strcspn(line, "\r\n")] = 0;
        char *const eq = std::strchr(line, '=');
        if (!eq || (std::strncmp(line, "NFS_", 4) != 0 && std::strncmp(line, "PS2_", 4) != 0)) continue;
        *eq = 0;
        if (!std::getenv(line)) _putenv_s(line, eq + 1);
    }
    std::fclose(f);
}

}  // namespace
