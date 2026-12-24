#pragma once

// THE INSTALLED GAME STARTS FROM ITS OWN PROGRAM (the lead, 2026-12-24: "we need proper game launch file, So a file named Need For
// Speed Hot Pursuit 2 .exe or .app or etc. No more bash or .sh"). The installers (release-dev setup/portsetup/build.py InstallGame)
// put the program in the game folder as "Need For Speed Hot Pursuit 2[.exe]" (the Mac: "Need For Speed Hot Pursuit 2.app", the
// folder holding the .app is the game folder) beside disc/ (the disc's boot file and its .iso), data/ and Saves/. Started with no
// game program on its command line (a double-click, a shortcut, the Dock, a .desktop launcher), the program finds them itself and
// runs as the old start files did: <folder>/disc/<boot> --disc <folder>/disc/<image>.iso --window --widescreen --memcard
// <folder>/Saves/memcard.ps2, in the game folder (keys.ini, logs/, screenshots/ and the data root data/ are relative to it). The
// mode and the native renderer are the release's defaults (native/release_env.cpp). Switches given after the program (--fullscreen,
// --memcard ...) come after these, so they win. A program with no such folder beside it (our build folders) is not changed.
// Used before main by the settings readers (host/launch.cpp, launch_win.cpp, launch_mac.cpp) and by main itself.

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <climits>
#include <cstdlib>
#else
#include <climits>
#include <unistd.h>
#endif

namespace installed {

inline std::filesystem::path program_file() {
#if defined(_WIN32)
    std::wstring buffer(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (n == 0 || n >= buffer.size()) return {};
    buffer.resize(n);
    return std::filesystem::path(buffer);
#elif defined(__APPLE__)
    char buffer[PATH_MAX * 2];
    std::uint32_t size = sizeof buffer;
    if (_NSGetExecutablePath(buffer, &size) != 0) return {};
    char real[PATH_MAX];
    return std::filesystem::path(realpath(buffer, real) ? real : buffer);
#else
    char buffer[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", buffer, sizeof buffer - 1);
    if (n <= 0) return {};
    return std::filesystem::path(std::string(buffer, static_cast<std::size_t>(n)));
#endif
}

// the disc's boot file in <folder>/disc: SLUS_203.62 (the release), else any name of its shape (XXXX_NNN.NN)
inline std::filesystem::path boot_file(const std::filesystem::path &disc) {
    std::error_code error;
    if (std::filesystem::is_regular_file(disc / "SLUS_203.62", error)) return disc / "SLUS_203.62";
    for (std::filesystem::directory_iterator it(disc, error), end; !error && it != end; it.increment(error)) {
        const std::string name = it->path().filename().string();
        if (name.size() == 11 && name[4] == '_' && name[8] == '.' && it->is_regular_file(error)) return it->path();
    }
    return {};
}

inline std::filesystem::path disc_image(const std::filesystem::path &disc) {
    std::error_code error;
    for (std::filesystem::directory_iterator it(disc, error), end; !error && it != end; it.increment(error)) {
        std::string ext = it->path().extension().string();
        for (char &c : ext) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        if (ext == ".iso" && it->is_regular_file(error)) return it->path();
    }
    return {};
}

// the installed game folder this program belongs to (its own folder; a Mac app's: the folder holding the .app), or empty
inline std::filesystem::path folder() {
    std::filesystem::path dir = program_file().parent_path();
    if (dir.empty()) return {};
#if defined(__APPLE__)
    // <folder>/Need For Speed Hot Pursuit 2.app/Contents/MacOS/<program>
    if (dir.filename() == "MacOS" && dir.parent_path().filename() == "Contents" && dir.parent_path().parent_path().extension() == ".app")
        dir = dir.parent_path().parent_path().parent_path();
#endif
    if (boot_file(dir / "disc").empty() || disc_image(dir / "disc").empty()) return {};
    return dir;
}

inline std::string text(const std::filesystem::path &p) {
#if defined(_WIN32)
    const std::wstring w = p.wstring();  // (UTF-8, as the rest of the program's paths: ps2::os::utf8)
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
#else
    return p.string();
#endif
}

// no game program among the words (none at all, or only switches: "--fullscreen"); the Mac's old "-psn_..." word is not one
inline bool no_program(const std::vector<std::string> &given) {
    for (const std::string &w : given)
        if (w.rfind("-psn_", 0) != 0) return w.rfind("--", 0) == 0;
    return true;
}

// the installed game's command for a start with no game program given (words: the command line, the program first), or false.
// dir: the game folder found (the caller makes it the working folder).
inline bool command(const std::vector<std::string> &words, std::vector<std::string> &out, std::filesystem::path *dir = nullptr) {
    const std::vector<std::string> given(words.size() > 1 ? words.begin() + 1 : words.end(), words.end());
    if (!no_program(given)) return false;
    const std::filesystem::path g = folder();
    if (g.empty()) return false;
    out = {words.empty() ? std::string("ps2run") : words[0], text(boot_file(g / "disc")), "--disc", text(disc_image(g / "disc")),
           "--window", "--widescreen", "--memcard", text(g / "Saves" / "memcard.ps2")};
    for (const std::string &w : given)
        if (w.rfind("-psn_", 0) != 0) out.push_back(w);
    std::error_code error;
    std::filesystem::create_directories(g / "Saves", error);
    if (dir) *dir = g;
    return true;
}

}  // namespace installed
