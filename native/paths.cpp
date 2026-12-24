#include "paths.hpp"

#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <sys/stat.h>
#include <map>
#include <mutex>

namespace native::paths {
namespace {

// the data root, ending in '/'. (2026-12-24, the lead's Mac app and PS5 package: no events, car fit or snow icon, the cars alone)
// a found root is kept; "not found" ("../../", the development tree) is asked again, once a second at most, until one is: the
// installed game's run folder is set by host/launch_mac.cpp / main (the Mac: initialisers run in link order, a priority does not
// hold) and the console's NFS_DATA_DIR by host/ps5.cpp's start - both after code that may already ask here
const std::string &root() {
    static std::mutex lock;
    static std::string found;
    static const std::string none = "../../";
    static std::chrono::steady_clock::time_point asked{};
    std::lock_guard<std::mutex> hold(lock);
    if (!found.empty()) return found;
    const auto now = std::chrono::steady_clock::now();
    if (asked != std::chrono::steady_clock::time_point{} && now - asked < std::chrono::seconds(1)) return none;
    asked = now;
    if (const char *e = std::getenv("NFS_DATA_DIR"); e && *e) {
        found = e;
        if (found.back() != '/') found += '/';
        return found;
    }
    // through stat, not std::filesystem: the console refuses a title's chdir, and host/launch.cpp resolves a relative path against
    // the run folder in the C calls it wraps (stat, fopen, open ...) - std::filesystem's own calls go round them
    const auto is_dir = [](const char *path) {
        struct stat st{};
        return ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
    };
    if (is_dir("data/exports") || is_dir("data/tuning")) return found = "data/";
    return none;
}

}  // namespace

const std::string &exports() {
    static const std::string dir = [] {
        if (const char *e = std::getenv("NFS_EXPORTS_DIR"); e && *e) {
            std::string d = e;
            return d.back() == '/' ? d : d + "/";
        }
        if (root() != "../../") return root() + "exports/";
        return std::string("data/exports/");  // (the release: the data folder beside the game's run folder)
    }();
    return dir;
}

const char *data(const char *rel) {
    static std::mutex lock;
    static std::map<std::string, const std::string *> made;
    static std::deque<std::string> keep;  // never moves its strings: the pointers handed out stay valid
    const std::string full = root() + rel;  // (by the whole path: the root may be found after a first answer)
    std::lock_guard<std::mutex> hold(lock);
    auto it = made.find(full);
    if (it == made.end()) {
        keep.push_back(full);
        it = made.emplace(full, &keep.back()).first;
    }
    return it->second->c_str();
}

}  // namespace native::paths
