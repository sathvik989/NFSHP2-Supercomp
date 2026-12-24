// One start-up for the PC and the console: see launch.hpp. The path layer is host/ps5.cpp's (the helper's, H145 2c),
// moved here so the PC runs through it too.

#include "launch.hpp"
#ifndef PS2_PLATFORM_PS5
#include "installed.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

extern char **environ;

extern "C" {
char *__real_getenv(const char *);
std::FILE *__real_fopen(const char *, const char *);
int __real_open(const char *, int, ...);
int __real_stat(const char *, struct stat *);
int __real_lstat(const char *, struct stat *);
int __real_mkdir(const char *, mode_t);
DIR *__real_opendir(const char *);
int __real_access(const char *, int);
ssize_t __real_readlink(const char *, char *, std::size_t);
int __real_rmdir(const char *);
int __real_unlink(const char *);
int __real_remove(const char *);
int __real_rename(const char *, const char *);
int __real_truncate(const char *, off_t);
int __real_utimes(const char *, const struct timeval *);
int __real_chmod(const char *, mode_t);
char *__real_realpath(const char *, char *);
int __real_chdir(const char *);
}

namespace launch {

std::string g_root, g_writable, g_cwd, g_logs;

namespace {

#ifdef PS2_PLATFORM_PS5
constexpr bool kConsole = true;
#else
constexpr bool kConsole = false;
#endif

bool g_sim = false;                                        // the PC in the console's conditions (NFS_CONSOLE_SIM)
char g_sim_root[1024] = {}, g_sim_writable[1024] = {};     // (set in .preinit_array: no allocation there)
std::atomic<bool> g_switches_set{!kConsole};               // false until the console's (or the simulation's) switches are in

// --- the switches' record (getenv, wrapped) ----------------------------------------------------------------------------
// Where each value came from: the process's environment at its start, a default, launch.ini; and every switch read, with
// whether it was read before the switches were set. Fixed arrays: getenv is called in .preinit_array and from any thread.
enum Source : char { kNone = 0, kEnv = 'e', kDefault = 'd', kIni = 'i', kKept = 'k', kSettings = 's' };
struct Origin { char name[48]; Source source; };
struct Read { char name[48]; bool early; std::atomic<int> count{0}; };
constexpr int kOrigins = 256, kReads = 512;
Origin g_origins[kOrigins];
std::atomic<int> g_origin_count{0};
Read g_reads[kReads];
std::atomic<int> g_read_count{0};
std::atomic_flag g_read_lock = ATOMIC_FLAG_INIT;

bool ours(const char *name) {
    return name && (std::strncmp(name, "NFS_", 4) == 0 || std::strncmp(name, "PS2_", 4) == 0 || std::strncmp(name, "PS5_", 4) == 0);
}

void note_origin(const char *name, std::size_t length, Source source) {
    if (length >= sizeof Origin::name) return;
    const int n = g_origin_count.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i)
        if (std::strncmp(g_origins[i].name, name, length) == 0 && g_origins[i].name[length] == 0) {
            g_origins[i].source = source;
            return;
        }
    if (n >= kOrigins) return;
    std::memcpy(g_origins[n].name, name, length), g_origins[n].name[length] = 0, g_origins[n].source = source;
    g_origin_count.store(n + 1, std::memory_order_release);
}

Source origin_of(const char *name) {
    const int n = g_origin_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (std::strcmp(g_origins[i].name, name) == 0) return g_origins[i].source;
    return kNone;
}

void note_read(const char *name) {
    if (!ours(name) || std::strlen(name) >= sizeof Read::name) return;
    while (g_read_lock.test_and_set(std::memory_order_acquire)) {}
    const int n = g_read_count.load(std::memory_order_relaxed);
    int at = -1;
    for (int i = 0; i < n && at < 0; ++i)
        if (std::strcmp(g_reads[i].name, name) == 0) at = i;
    if (at < 0 && n < kReads) {
        at = n;
        std::strcpy(g_reads[n].name, name);
        g_reads[n].early = !g_switches_set.load(std::memory_order_acquire);
        g_read_count.store(n + 1, std::memory_order_release);
    }
    if (at >= 0) g_reads[at].count.fetch_add(1, std::memory_order_relaxed);
    g_read_lock.clear(std::memory_order_release);
}

// --- 1. the switches first -----------------------------------------------------------------------------------------------
// The console's defaults (H145 2c: the PC's run command's switches), set unless the environment or launch.ini has them.
const char *const kDefaults[][2] = {
    {"NFS_NATIVE_REPLACE", "1"}, {"PS2_OUTPUT", "3840x2160"}, {"PS2_DISPLAY_SCALE", "3"}, {"PS2_NO_LOG_COPY", "1"},
    {"PS2_STUTTER_LOG", "0"},    {"PS2_NO_WATCHDOG", "1"},    {"NFS_SLOW_LOG", "25"},     {"NFS_TEX_SUM", "1"},  {"PS2_DISC_LOG", "1"},  {"PS2_DISC_MEMORY", "1"},  {"PS2_RT_KEEP", "1"},
    {"PS2_MEMORY_LOG", "1"},  // (H153: every 5 s what the run holds on to)
    {"NFS_ENCODE_STAGE", "1"},  // (H131; the lead play-tested it on the PC, 2026-12-15: smooth)
    // (NFS_TEX_SUM, PS2_DISC_LOG: while the console's car skins are wrong and its races stall, H145)
};
// The PC in the console's conditions keeps these from the shell: they run the test, not the game (muted, the gameplay
// oracle's seed and checks, the recorder, the frame log)
const char *const kHarness[] = {"PS2_MUTE", "PS2_RUMBLE", "NFS_GAMEPLAY_SEED", "NFS_GAMEPLAY_HOLD", "NFS_GAMEPLAY_CHECK", "NFS_GAMEPLAY_LOG",
                                "PS2_FRAME_LOG", "PS2_FLIGHT", "PS2_FLIGHT_GPU_MS", "PS2_FLIGHT_POKE", "PS2_FLIGHT_POKE_S", "NFS_CONSOLE_SIM",
                                "NFS_CONSOLE_SIM_WRITABLE", "NFS_CONSOLE_SIM_TITLE"};

// launch.ini's NAME=value lines (C calls only: also run from .preinit_array). As settings.ini (H155, the game's Graphics menu:
// the same lines, written by native/settings.cpp) only names nothing has set yet, or our own defaults: the shell and
// launch.ini win
void early_launch(const char *file, Source source = kIni) {
    const int fd = __real_open(file, O_RDONLY);
    if (fd < 0) return;
    static char text[8192];
    const long n = ::read(fd, text, sizeof text - 1);
    ::close(fd);
    if (n <= 0) return;
    text[n] = 0;
    for (char *line = text; line && *line;) {
        char *end = std::strchr(line, '\n');
        if (end) *end = 0;
        if (char *cr = std::strchr(line, '\r')) *cr = 0;
        while (*line == ' ' || *line == '\t') ++line;
        char *eq = std::strchr(line, '=');
        if (*line && *line != '#' && eq && std::strncmp(line, "args=", 5) != 0) {
            *eq = 0;
            if (source == kIni || (ours(line) && (!__real_getenv(line) || origin_of(line) == kDefault))) {
                ::setenv(line, eq + 1, 1);
                note_origin(line, std::strlen(line), source);
            }
            *eq = '=';
        }
        if (end) *end = '\n';
        line = end ? end + 1 : nullptr;
    }
}

// the PC's settings.ini: beside the memory card (--memcard), else in the run folder; only for a game in a window (--window) - the
// checks and the headless runs start without one, whatever the menu was last set to. The path is kept for the menu's saving
// (NFS_SETTINGS_FILE)
void pc_settings() {
    static char words[8192];
    const int fd = __real_open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return;
    const long n = ::read(fd, words, sizeof words - 1);
    ::close(fd);
    if (n <= 0) return;
    words[n] = 0;
    bool window = false;
    const char *card = nullptr;
    std::vector<std::string> given;
    for (const char *w = words; w < words + n; w += std::strlen(w) + 1) {
        given.emplace_back(w);
        if (std::strcmp(w, "--window") == 0 || std::strcmp(w, "--fullscreen") == 0) window = true;
        if (std::strcmp(w, "--memcard") == 0 && w + std::strlen(w) + 1 < words + n) card = w + std::strlen(w) + 1;
    }
#ifndef PS2_PLATFORM_PS5
    // the installed game started from its own program (host/installed.hpp): main() takes the same command; its folder the run folder now,
    // before any initialiser reads a relative path (data/, keys.ini)
    static std::vector<std::string> own;
    std::filesystem::path folder;
    if (installed::command(given, own, &folder)) {
        if (__real_chdir(folder.c_str()) != 0) {}
        window = true;
        card = nullptr;
        for (std::size_t i = 1; i + 1 < own.size(); ++i)
            if (own[i] == "--memcard") card = own[i + 1].c_str();
    }
#endif
    if (!window) return;
    static char file[1100];
    const char *const slash = card ? std::strrchr(card, '/') : nullptr;
    std::snprintf(file, sizeof file, "%.*s%ssettings.ini", slash ? static_cast<int>(slash - card) : 0, slash ? card : "", slash ? "/" : "");
    ::setenv("NFS_SETTINGS_FILE", file, 0);
    early_launch(__real_getenv("NFS_SETTINGS_FILE"), kSettings);
}

void early_environment() {
    // the environment the process was started with: the record's "environment" values
    for (char **e = environ; e && *e; ++e)
        if (ours(*e))
            if (const char *eq = std::strchr(*e, '=')) note_origin(*e, static_cast<std::size_t>(eq - *e), kEnv);
    if (!kConsole) {
        const char *sim = __real_getenv("NFS_CONSOLE_SIM");
        if (!sim || !*sim) return pc_settings();  // the PC as it is: the shell's switches, the menu's settings under them
        g_sim = true;
        g_switches_set.store(false, std::memory_order_release);
        std::snprintf(g_sim_root, sizeof g_sim_root, "%s", sim);
        const char *w = __real_getenv("NFS_CONSOLE_SIM_WRITABLE"), *home = __real_getenv("HOME");
        if (w && *w) std::snprintf(g_sim_writable, sizeof g_sim_writable, "%s", w);
        else std::snprintf(g_sim_writable, sizeof g_sim_writable, "%s/.cache/nfshp2_console_sim", home ? home : "/tmp");
        // the shell's switches away, but the test's own (kHarness)
        for (bool cleared = true; cleared;) {
            cleared = false;
            for (char **e = environ; e && *e && !cleared; ++e) {
                const char *eq = std::strchr(*e, '=');
                if (!eq || !ours(*e)) continue;
                char name[64];
                const std::size_t length = std::min<std::size_t>(static_cast<std::size_t>(eq - *e), sizeof name - 1);
                std::memcpy(name, *e, length), name[length] = 0;
                bool keep = false;
                for (const char *h : kHarness) keep = keep || std::strcmp(h, name) == 0;
                if (keep) {
                    note_origin(name, length, kKept);
                    continue;
                }
                ::unsetenv(name);
                note_origin(name, length, kNone);
                cleared = true;  // (environ changed under us: walk it again)
            }
        }
    }
    for (const auto &d : kDefaults)
        if (!__real_getenv(d[0])) ::setenv(d[0], d[1], 0), note_origin(d[0], std::strlen(d[0]), kDefault);
    if (kConsole) {
        early_launch("/app0/launch.ini");  // (the title's own: HP2 Raceday / Racenight - the stress titles, 2026-12-15)
        // the game's own settings, not for a title with a name (Day, Night, the Audit: what they measure does not follow the menu)
        if (const char *title = __real_getenv("NFS_TITLE"); !title || !*title) {
            // (2026-12-24, the lead: the release package's Graphics choices did not hold after a restart) in the folder the title can
            // write - /data/nfshp2, else its own /download0/nfshp2 (without ShadowMountPlus the release package made no /data/nfshp2:
            // no logs there either) - as host/ps5.cpp's writable folder. C calls only (.preinit_array: no allocation)
            static char settings[96] = "/data/nfshp2/settings.ini";
            // the release package (the installed game inside it: /app0/disc and /app0/data) never counts on /data (the lead: "it can no
            // longer see the /data stuff"): its own /download0 first; the development packages keep /data first
            struct stat st{};
            const bool package = __real_stat("/app0/disc", &st) == 0 && __real_stat("/app0/data", &st) == 0;
            const char *const order[2] = {package ? "/download0/nfshp2" : "/data/nfshp2", package ? "/data/nfshp2" : "/download0/nfshp2"};
            for (const char *w : order) {
                char probe[96];
                if (__real_mkdir(w, 0777) != 0 && errno != EEXIST) continue;
                std::snprintf(probe, sizeof probe, "%s/.writable", w);
                if (std::FILE *f = __real_fopen(probe, "w")) {
                    std::fclose(f);
                    std::snprintf(settings, sizeof settings, "%s/settings.ini", w);
                    break;
                }
            }
            ::setenv("NFS_SETTINGS_FILE", settings, 0);
            early_launch(settings, kSettings);
        }
        early_launch("/data/nfshp2/data/launch.ini");  // (the stick's, copied by nfshp2_log.elf)
        early_launch("/data/nfshp2/launch.ini");  // (the writable folder's wins)
    } else {
        char file[1100];
        if (const char *title = __real_getenv("NFS_CONSOLE_SIM_TITLE"); title && *title) early_launch(title);  // (the PC as a stress title: its launch.ini)
        std::snprintf(file, sizeof file, "%s/launch.ini", g_sim_root);
        early_launch(file);
        std::snprintf(file, sizeof file, "%s/launch.ini", g_sim_writable);
        early_launch(file);
    }
    // NFS_TELEMETRY_DIR=<folder> (the stress titles' launch.ini): the PC stress test's telemetry (scripts/telemetry.py
    // play), every file in that folder - on the console the INTERNAL drive (/data/nfshp2/...): some of these logs write
    // from the game thread, and a write to the USB stick can block it for seconds (boot 6); copied to the drive at the end
    if (const char *dir = __real_getenv("NFS_TELEMETRY_DIR"); dir && *dir) {
        static const char *const kTelemetry[][2] = {
            // (H151: no log a picture - boot 9's froze the console's drawing thread; ps5_frames.txt has the frame's numbers)
            {"PS2_FRAME_LOG", "frames.log"}, {"NFS_POSITION_LOG", "position.log"},
        };
        char path[1200];
        std::snprintf(path, sizeof path, "%s/", dir);  // (the folder and its parents: ours may not be made yet)
        for (char *at = path + 1; *at; ++at)
            if (*at == '/') *at = 0, __real_mkdir(path, 0777), *at = '/';
        for (const auto &t : kTelemetry)
            if (!__real_getenv(t[0])) std::snprintf(path, sizeof path, "%s/%s", dir, t[1]), ::setenv(t[0], path, 0), note_origin(t[0], std::strlen(t[0]), kIni);
        for (const char *on : {"PS2_PRESENT_LOG=1", "PS2_RT_STATS=1"}) {
            char name[64];
            const char *eq = std::strchr(on, '=');
            std::snprintf(name, sizeof name, "%.*s", static_cast<int>(eq - on), on);
            if (!__real_getenv(name)) ::setenv(name, eq + 1, 0), note_origin(name, std::strlen(name), kIni);
        }
    }
    // NFS_FIT=1 (the drive's launch.ini; H150 A2, a DIAGNOSIS run, never one that is measured): a stress title also writes what
    // the game was given and made of it, for scripts/fit_compare.py against the PC's run of the same drive
    if (const char *fit = __real_getenv("NFS_FIT"), *dir = __real_getenv("NFS_TELEMETRY_DIR"), *stress = __real_getenv("NFS_STRESS");
        fit && *fit == '1' && dir && *dir && stress && *stress) {
        char path[1200];
        ::setenv("PS2_FIT_DIR", dir, 0), note_origin("PS2_FIT_DIR", 11, kIni);
        static const char *const kFit[][2] = {{"NFS_GAMEPLAY_LOG", "gameplay.log"}, {"NFS_FRAME_STATE_LOG", "frame_state.log"}};
        for (const auto &t : kFit)
            if (!__real_getenv(t[0])) std::snprintf(path, sizeof path, "%s/%s", dir, t[1]), ::setenv(t[0], path, 0), note_origin(t[0], std::strlen(t[0]), kIni);
    }
    ::setenv("NFS_MODE", "modern", 1);  // (the console is Modern only: the lead, 2026-12-14)
    note_origin("NFS_MODE", 8, kDefault);
    ::setenv("PS5_EARLY_ENV", "1", 1);
    g_switches_set.store(true, std::memory_order_release);
}
#ifdef PS2_PLATFORM_PS5
// the console: its start code (app_crt) runs .preinit_array with its C library already loaded, before every initialiser
__attribute__((section(".preinit_array"), used)) void (*const g_early)() = early_environment;
#else
// the PC: glibc runs .preinit_array BEFORE its own start-up has set `environ` (getenv sees nothing, and a setenv there is
// lost when libc sets it): a constructor of the first priority instead - after libc, before every initialiser of the
// program at the default priority (the linker sorts .init_array by priority across the whole program)
__attribute__((constructor(101))) void early_constructor() { early_environment(); }
#endif

bool is_file(const std::string &p) {
    struct stat s{};
    return __real_stat(p.c_str(), &s) == 0 && S_ISREG(s.st_mode);
}
bool is_dir(const std::string &p) {
    struct stat s{};
    return __real_stat(p.c_str(), &s) == 0 && S_ISDIR(s.st_mode);
}
bool make_dir(const std::string &p) { return __real_mkdir(p.c_str(), 0777) == 0 || errno == EEXIST; }

// --- the path layer (host/ps5.cpp's, H145 2c) ---------------------------------------------------------------------------
std::string norm(const std::string &path) {  // an absolute path without . and .. steps
    std::vector<std::string> parts;
    std::size_t at = 0;
    while (at <= path.size()) {
        const std::size_t end = std::min(path.find('/', at), path.size());
        const std::string step = path.substr(at, end - at);
        if (step == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!step.empty() && step != ".") {
            parts.push_back(step);
        }
        at = end + 1;
    }
    std::string out;
    for (const std::string &step : parts) out += "/" + step;
    return out.empty() ? "/" : out;
}

// Every file asked for and not there, once each: in the report, and (the console's conditions) <logs>/missing.txt
std::mutex g_missing_lock;
std::vector<std::string> g_missing;
std::unordered_set<std::string> g_missing_seen;
std::vector<std::string> g_outside;  // (the PC in the console's conditions) writes outside the writable folder: refused on the console
// every file opened for reading, once each, as asked (the path before the layer): the report lists them, so a PC run and
// a console / console-conditions run can be compared file by file (2026-12-15: the new stress drives went another way
// on the drive's data - which file differs?)
std::unordered_set<std::string> g_opened_seen;
std::vector<std::string> g_opened;
void note_opened(const char *given, const std::string &to) {
    if (!given) return;
    std::lock_guard<std::mutex> hold(g_missing_lock);
    if (g_opened.size() >= 8000 || !g_opened_seen.insert(to).second) return;
    g_opened.push_back(to);
}

void note_missing(const char *call, const std::string &path, int error) {
    if (!console_conditions()) return;
    std::lock_guard<std::mutex> hold(g_missing_lock);
    if (g_missing.size() >= 4000 || !g_missing_seen.insert(path).second) return;
    char line[700];
    std::snprintf(line, sizeof line, "%s %s (errno %d)", call, path.c_str(), error);
    g_missing.emplace_back(line);
    static int fd = -2;
    if (fd == -2 && !g_logs.empty()) fd = __real_open((g_logs + (kConsole ? "/ps5_missing.txt" : "/missing.txt")).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        std::strcat(line, "\n");
        if (::write(fd, line, std::strlen(line)) < 0) {}
    }
    errno = error;
}

}  // namespace

bool console_conditions() { return kConsole || g_sim; }
const char *where() { return kConsole ? "the console" : g_sim ? "the PC in the console's conditions" : "the PC"; }

std::string resolve(const char *given, bool write) {
    if (!given || !*given || g_cwd.empty()) return given ? given : "";
    const std::string full = norm(given[0] == '/' ? std::string(given) : g_cwd + "/" + given);
    if (g_writable.empty() || g_root.empty() || g_root == g_writable) return full;
    const bool under_root = full.size() > g_root.size() && full.compare(0, g_root.size(), g_root) == 0 && full[g_root.size()] == '/';
    if (!under_root) {
        // (the PC in the console's conditions: a write that the console's sandbox would refuse - outside our folder)
        if (write && g_sim && full.compare(0, g_writable.size(), g_writable) != 0 && full.compare(0, 5, "/tmp/") != 0 && full.compare(0, 5, "/dev/") != 0) {
            std::lock_guard<std::mutex> hold(g_missing_lock);
            if (g_outside.size() < 200 && std::find(g_outside.begin(), g_outside.end(), full) == g_outside.end()) g_outside.push_back(full);
        }
        return full;
    }
    const std::string mine = g_writable + "/files" + full.substr(g_root.size());
    if (write) {
        for (std::size_t at = g_writable.size() + 1; (at = mine.find('/', at)) != std::string::npos; ++at) __real_mkdir(mine.substr(0, at).c_str(), 0777);
        return mine;
    }
    struct stat st{};
    if (__real_stat(mine.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) return mine;
    if (__real_stat(full.c_str(), &st) != 0 && __real_stat(mine.c_str(), &st) == 0) return mine;  // (a folder only we made)
    return full;
}

void read_launch(const std::string &file, std::string *args) {
    std::FILE *f = __real_fopen(file.c_str(), "r");
    if (!f) return;
    char line[1024];
    while (std::fgets(line, sizeof line, f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        if (s.compare(0, 5, "args=") == 0 && args) *args += " " + s.substr(5);
    }
    std::fclose(f);
}

namespace {
void set_default(const char *name, const std::string &value) {
    if (!__real_getenv(name)) ::setenv(name, value.c_str(), 0), note_origin(name, std::strlen(name), kDefault);
}
std::once_flag g_timer;
void start_report_timer() {
    std::call_once(g_timer, [] {
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(15));
            report_now();
            std::this_thread::sleep_for(std::chrono::seconds(45));
            report_now();
        }).detach();
    });
}
}  // namespace

std::string installed_disc(const std::string &root) {  // the installed game folder's disc image (<root>/disc/*.iso), or ""
    std::string found;
    if (DIR *d = ::opendir((root + "/disc").c_str())) {
        while (dirent *e = ::readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() > 4 && (name.compare(name.size() - 4, 4, ".iso") == 0 || name.compare(name.size() - 4, 4, ".ISO") == 0)) found = root + "/disc/" + name;
        }
        ::closedir(d);
    }
    return found;
}

void finish_command(int *argc, char ***argv, const char *const *extra, int extra_count) {
    const std::string run = g_root + "/tools/ps2-native-recomp", game = run + "/games/nfshp2release/";
    // (2026-12-24, the release's all-in-one package) the data root an INSTALLED GAME FOLDER - disc/<image>.iso, disc/SLUS_203.62,
    // data/ - as the PC installers make it: the game runs from it as Play.bat does (paths.cpp finds data/ beside it)
    const std::string installed_iso = is_dir(run) ? std::string() : installed_disc(g_root);
    if (is_dir(game + "unpacked")) set_default("NFS_UNPACKED", game + "unpacked");
    // THE STRESS TITLES (the lead, 2026-12-15: "HP2raceday ... boots straight to the stress test race and logs whatever
    // telemetry we need"; HP2racenight: the night drive with ray tracing): NFS_STRESS=<folder under the data root's
    // stress/> (its launch.ini says which) - the race file (race.txt -> NFS_DEBUG_RACE), the drive's recording replayed
    // from the boot (drive.inputs, --replay-continue as scripts/telemetry.py play), a FRESH copy of the card it was made
    // with every start (stress_<name>.ps2 and its side files: a replay must start from the same card), and the game ends
    // half a second after the drive's last frame (end.txt). As the PC's scripts/stress_test.sh.
    std::string card = (g_writable.empty() ? g_root : g_writable) + "/nfshp2release.ps2";
    std::vector<std::string> stress_words;
    if (const char *name = __real_getenv("NFS_STRESS"); name && *name) {
        const std::string folder = g_root + "/stress" + (std::strcmp(name, ".") == 0 ? std::string() : "/" + std::string(name));
        const std::string mine = (g_writable.empty() ? g_root : g_writable) + "/stress_" + (std::strcmp(name, ".") == 0 ? std::string("pack") : std::string(name));
        const auto copy = [](const std::string &from, const std::string &to) {
            std::FILE *in = __real_fopen(from.c_str(), "rb");
            if (!in) return false;
            std::FILE *out = __real_fopen(to.c_str(), "wb");
            if (!out) return std::fclose(in), false;
            char buffer[65536];
            for (std::size_t n; (n = std::fread(buffer, 1, sizeof buffer, in)) > 0;) std::fwrite(buffer, 1, n, out);
            std::fclose(in), std::fclose(out);
            return true;
        };
        const bool card_ok = copy(folder + "/drive.inputs.ps2", mine + ".ps2");
        for (const char *side : {"newcars", "carorder", "events", "custom"}) {
            copy(folder + "/nfshp2release.ps2." + side, mine + ".ps2." + side);
            copy(folder + "/nfshp2release_modern.ps2." + side, mine + "_modern.ps2." + side);
        }
        long end = 0;
        if (std::FILE *f = __real_fopen((folder + "/end.txt").c_str(), "r")) {
            if (std::fscanf(f, "%ld", &end) != 1) end = 0;
            std::fclose(f);
        }
        set_default("NFS_DEBUG_RACE", folder + "/race.txt");
        card = mine + ".ps2";
        stress_words = {"--replay", folder + "/drive.inputs", "--replay-continue", "--no-record"};
        if (end > 0) stress_words.push_back("--frames"), stress_words.push_back(std::to_string(end + 30));
        std::fprintf(stderr, "[launch] stress title: %s (card %s, the drive's end frame %ld)%s\n", folder.c_str(), card_ok ? "copied fresh" : "NOT FOUND", end,
                     card_ok ? "" : " - the replay will not match");
    }
    static std::vector<std::string> words;
    if (installed_iso.empty())
        words = {"ps2run", game + "disc/SLUS_203.62", "--disc", game + "disc.iso", "--window", "--widescreen", "--memcard", card};
    else
        words = {"ps2run", g_root + "/disc/SLUS_203.62", "--disc", installed_iso, "--window", "--widescreen", "--memcard", card};
    words.insert(words.end(), stress_words.begin(), stress_words.end());
    std::string args;
    if (!g_writable.empty()) read_launch(g_writable + "/launch.ini", &args);
    if (args.empty() && !g_root.empty()) read_launch(g_root + "/launch.ini", &args);
    for (std::size_t at = 0; at < args.size();) {
        const std::size_t end = std::min(args.find(' ', at), args.size());
        if (end > at) words.push_back(args.substr(at, end - at));
        at = end + 1;
    }
    for (int i = 0; i < extra_count; ++i) words.emplace_back(extra[i]);
    static std::vector<char *> pointers;
    pointers.clear();
    for (std::string &w : words) pointers.push_back(w.data());
    pointers.push_back(nullptr);
    *argc = static_cast<int>(words.size());
    *argv = pointers.data();
    start_report_timer();
}

void pc_startup(int *argc, char ***argv) {
    if (!g_sim) {  // the PC as it is: the report only (in the run folder's logs/)
        g_logs = "logs";
        make_dir(g_logs);
        start_report_timer();
        return;
    }
    // THE CONSOLE'S CONDITIONS: the data root read-only, ours beside it, the console's folders and command line.
    // NFS_TITLE=<name> (a stress title's launch.ini: raceday / racenight; the lead 2026-12-15: "make sure it cleanly
    // outputs logs to different corresponding folders"): its own folder - <writable>_<name> - as on the console
    // (/data/nfshp2_<name>, the drive's nfshp2/logs_<name>)
    std::string writable = g_sim_writable;
    if (const char *title = __real_getenv("NFS_TITLE"); title && *title && !__real_getenv("NFS_CONSOLE_SIM_WRITABLE")) writable += std::string("_") + title;
    g_root = norm(g_sim_root), g_writable = norm(writable);
    make_dir(g_writable), make_dir(g_writable + "/logs"), make_dir(g_writable + "/cache"), make_dir(g_writable + "/cache/radv");
    g_logs = g_writable + "/logs";
    g_cwd = g_root + "/tools/ps2-native-recomp";  // (the run folder: ours, as on the console)
    // the system's working folder = the run folder on the data root (2026-12-15): on the PC the C++ library is a shared
    // library, and --wrap does not reach the calls made inside it (std::filesystem, file streams) - with the working
    // folder at / those missed every relative path (tuning/gt_fit.txt: the GT cars' fits, a different race), where the
    // console's layer (libc++ linked in, wrapped) finds them. Relative reads now resolve as on the console.
    if (__real_chdir(g_cwd.c_str()) != 0) {}
    set_default("XDG_CACHE_HOME", g_writable + "/cache");
    set_default("MESA_SHADER_CACHE_DIR", g_writable + "/cache/radv");
    ::setenv("HOME", g_root.c_str(), 1);  // (the console: the Modern cars' exports under $HOME/<data folder>/..., the data root)
    std::fprintf(stderr, "[launch] %s: data root %s (read-only), ours %s, run folder %s\n", where(), g_root.c_str(), g_writable.c_str(), g_cwd.c_str());
    finish_command(argc, argv, *argc > 1 ? const_cast<const char *const *>(*argv + 1) : nullptr, *argc > 1 ? *argc - 1 : 0);
}

// --- 3. the start-up report ----------------------------------------------------------------------------------------------
void report_now() {
    if (g_logs.empty()) return;
    const std::string path = g_logs + "/startup_report.txt";
    std::FILE *f = __real_fopen(path.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "# NFS HP2 start-up report: %s\n", where());
    std::fprintf(f, "data root   %s\nwritable    %s\nrun folder  %s\nlogs        %s\n\n", g_root.empty() ? "(the PC's workspace)" : g_root.c_str(),
                 g_writable.empty() ? "(the run folder)" : g_writable.c_str(), g_cwd.empty() ? "(the system's working folder)" : g_cwd.c_str(), g_logs.c_str());
    // the switches read: value, where it came from, and whether it was read before the start-up set them
    struct Row { std::string name, value; char source; bool early; int count; };
    std::vector<Row> rows;
    const int n = g_read_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        const char *v = __real_getenv(g_reads[i].name);
        rows.push_back({g_reads[i].name, v ? v : "", static_cast<char>(origin_of(g_reads[i].name)), g_reads[i].early, g_reads[i].count.load()});
    }
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.early != b.early ? a.early : a.name < b.name; });
    int early = 0;
    for (const Row &r : rows) early += r.early && console_conditions();
    std::fprintf(f, "# switches read: %zu%s\n", rows.size(), early ? "" : " (none read before the start-up set them)");
    if (early) std::fprintf(f, "# !! %d READ BEFORE THE START-UP SET THE SWITCHES (an initialiser before .preinit_array's? - this was the console's 84 ms race)\n", early);
    std::string unset;
    int unset_count = 0;
    for (const Row &r : rows) {
        const bool flagged = r.early && console_conditions();
        if (r.value.empty() && !flagged) {  // (the many switches nobody set: one compact list at the end)
            unset += (unset_count++ % 6 ? "  " : "\n   ") + r.name;
            continue;
        }
        const char *from = r.source == kEnv ? "environment" : r.source == kDefault ? "default" : r.source == kIni ? "launch.ini" : r.source == kSettings ? "settings.ini" : r.source == kKept ? "kept (test)" : r.value.empty() ? "unset" : "set by the code";
        std::fprintf(f, "%s%-34s = %-28s  %s, read %d x\n", flagged ? "!! " : "   ", r.name.c_str(), r.value.empty() ? "-" : r.value.c_str(), from, r.count);
    }
    std::fprintf(f, "\n# read and not set (their defaults in the code): %d%s\n", unset_count, unset.c_str());
    {
        std::lock_guard<std::mutex> hold(g_missing_lock);
        std::fprintf(f, "\n# files asked for and missing: %zu%s\n", g_missing.size(), console_conditions() ? "" : " (listed in the console's conditions only)");
        for (const std::string &m : g_missing) std::fprintf(f, "   %s\n", m.c_str());
        // the files opened for reading, relative to the data root (the PC: to the run folder's workspace) - sorted, so two
        // runs' lists diff line by line (scripts: diff <(sed -n '/^# files opened/,$p' a) <(... b))
        std::vector<std::string> opened;
        const std::string base = g_root.empty() ? std::string() : g_root + "/";
        for (std::string o : g_opened) {
            if (!base.empty() && o.compare(0, base.size(), base) == 0) o = o.substr(base.size());
            else if (o.compare(0, 6, "../../") == 0) o = o.substr(6);                                    // (the PC: the workspace's)
            else if (!o.empty() && o[0] != '/') o = "tools/ps2-native-recomp/" + o;                    // (the PC: the run folder's)
            if (const char *home = __real_getenv("HOME"); home && o.compare(0, std::strlen(home) + 1, std::string(home) + "/") == 0 && base.empty())
                o = o.substr(std::strlen(home) + 1);                                                    // (the PC: $HOME/<data folder>/...)
            if (o.compare(0, 5, "/dev/") == 0 || o.compare(0, 6, "/proc/") == 0 || o.compare(0, 5, "/sys/") == 0 || o.compare(0, 5, "/usr/") == 0 ||
                o.compare(0, 5, "/etc/") == 0 || o.find("/cache/") != std::string::npos || o.find(".cache") != std::string::npos)
                continue;  // (the system's and the caches: not the game's data)
            opened.push_back(o);
        }
        std::sort(opened.begin(), opened.end());
        std::fprintf(f, "\n# files opened for reading: %zu (relative to the data root)\n", opened.size());
        for (const std::string &o : opened) std::fprintf(f, "   %s\n", o.c_str());
        if (!g_outside.empty()) {
            std::fprintf(f, "\n# !! writes outside the writable folder (the console's sandbox refuses them): %zu\n", g_outside.size());
            for (const std::string &o : g_outside) std::fprintf(f, "   %s\n", o.c_str());
        }
    }
    std::fclose(f);
    std::fprintf(stderr, "[launch] start-up report: %s (%zu switches read%s)\n", path.c_str(), rows.size(), early ? ", SOME BEFORE THE START-UP" : "");
}

}  // namespace launch

// --- the wrapped calls (both hosts' link: --wrap=<name>) -------------------------------------------------------------------
extern "C" __attribute__((weak)) std::FILE *host_log_stream(const char *path);
extern "C" {
char *__wrap_getenv(const char *name) {
    launch::note_read(name);
    return __real_getenv(name);
}
std::FILE *__wrap_fopen(const char *path, const char *mode) {
    const bool write = mode && std::strpbrk(mode, "wa+") != nullptr;
    const std::string to = launch::resolve(path, write);
    std::FILE *f = nullptr;
    // (H151) the telemetry folder's logs on the console: through memory, the writer thread's file (host/ps5.cpp log_stream)
    if (host_log_stream && write && mode[0] == 'w')
        if (static const std::string dir = [] { const char *v = __real_getenv("NFS_TELEMETRY_DIR"); return v && *v ? std::string(v) + "/" : std::string(); }();
            !dir.empty() && to.compare(0, dir.size(), dir) == 0)
            f = host_log_stream(to.c_str());
    if (!f) f = __real_fopen(to.c_str(), mode);
    if (!f) launch::note_missing("fopen", to, errno);
    else if (!write) launch::note_opened(path, to);
    return f;
}
int __wrap_open(const char *path, int flags, ...) {
    va_list args;
    va_start(args, flags);
    const int mode = (flags & O_CREAT) ? va_arg(args, int) : 0;
    va_end(args);
    const std::string to = launch::resolve(path, (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0);
    const int fd = __real_open(to.c_str(), flags, mode);
    if (fd < 0) launch::note_missing("open", to, errno);
    else if (!(flags & (O_WRONLY | O_RDWR | O_CREAT))) launch::note_opened(path, to);
    return fd;
}
int __wrap_stat(const char *path, struct stat *st) {
    const std::string to = launch::resolve(path, false);
    const int r = __real_stat(to.c_str(), st);
    if (r != 0) launch::note_missing("stat", to, errno);
    return r;
}
int __wrap_lstat(const char *path, struct stat *st) { return __real_lstat(launch::resolve(path, false).c_str(), st); }
int __wrap_mkdir(const char *path, mode_t mode) { return __real_mkdir(launch::resolve(path, true).c_str(), mode); }
int __wrap_rmdir(const char *path) { return __real_rmdir(launch::resolve(path, true).c_str()); }
int __wrap_unlink(const char *path) { return __real_unlink(launch::resolve(path, true).c_str()); }
int __wrap_remove(const char *path) { return __real_remove(launch::resolve(path, true).c_str()); }
int __wrap_rename(const char *from, const char *to) {
    const std::string a = launch::resolve(from, false), b = launch::resolve(to, true);
    return __real_rename(a.c_str(), b.c_str());
}
int __wrap_truncate(const char *path, off_t length) { return __real_truncate(launch::resolve(path, true).c_str(), length); }
int __wrap_utimes(const char *path, const struct timeval *times) { return __real_utimes(launch::resolve(path, true).c_str(), times); }
int __wrap_chmod(const char *path, mode_t mode) { return __real_chmod(launch::resolve(path, true).c_str(), mode); }
char *__wrap_realpath(const char *path, char *out) { return __real_realpath(launch::resolve(path, false).c_str(), out); }
#ifndef PS2_PLATFORM_PS5
// (the PC: glibc's large-file names, which libstdc++'s file streams and std::filesystem call - without these a file opened
// through a C++ stream skipped the layer in the console's conditions: a relative path looked up from / and missed, and
// the game quietly fell back (track 67's own textures, 2026-12-15). The console's C library has no such names.)
int __real_open64(const char *, int, ...);
std::FILE *__real_fopen64(const char *, const char *);
int __real_stat64(const char *, struct stat64 *);
int __real_lstat64(const char *, struct stat64 *);
int __wrap_open64(const char *path, int flags, ...) {
    va_list args;
    va_start(args, flags);
    const int mode = (flags & O_CREAT) ? va_arg(args, int) : 0;
    va_end(args);
    const std::string to = launch::resolve(path, (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0);
    const int fd = __real_open64(to.c_str(), flags, mode);
    if (fd < 0) launch::note_missing("open", to, errno);
    else if (!(flags & (O_WRONLY | O_RDWR | O_CREAT))) launch::note_opened(path, to);
    return fd;
}
std::FILE *__wrap_fopen64(const char *path, const char *mode) {
    const bool write = mode && std::strpbrk(mode, "wa+") != nullptr;
    const std::string to = launch::resolve(path, write);
    std::FILE *f = __real_fopen64(to.c_str(), mode);
    if (!f) launch::note_missing("fopen", to, errno);
    else if (!write) launch::note_opened(path, to);
    return f;
}
int __wrap_stat64(const char *path, struct stat64 *st) {
    const std::string to = launch::resolve(path, false);
    const int r = __real_stat64(to.c_str(), st);
    if (r != 0) launch::note_missing("stat", to, errno);
    return r;
}
int __wrap_lstat64(const char *path, struct stat64 *st) { return __real_lstat64(launch::resolve(path, false).c_str(), st); }
#endif
// the run folder: ours, in the console's conditions (the console refuses chdir)
int __wrap_chdir(const char *path) {
    if (!launch::console_conditions() || launch::g_cwd.empty()) return __real_chdir(path);
    const std::string to = launch::resolve(path, false);
    struct stat st{};
    if (__real_stat(to.c_str(), &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    launch::g_cwd = to;
    return 0;
}
DIR *__wrap_opendir(const char *path) {
    const std::string to = launch::resolve(path, false);
    DIR *d = __real_opendir(to.c_str());
    if (!d) launch::note_missing("opendir", to, errno);
    return d;
}
int __wrap_access(const char *path, int mode) { return __real_access(launch::resolve(path, (mode & W_OK) != 0).c_str(), mode); }
ssize_t __wrap_readlink(const char *path, char *out, std::size_t size) { return __real_readlink(launch::resolve(path, false).c_str(), out, size); }
char *__real_getcwd(char *, std::size_t);
char *__wrap_getcwd(char *out, std::size_t size) {
    if (!launch::console_conditions() || launch::g_cwd.empty()) return __real_getcwd(out, size);
    const std::string &here = launch::g_cwd;
    if (!out) return ::strdup(here.c_str());
    if (size <= here.size()) {
        errno = ERANGE;
        return nullptr;
    }
    std::memcpy(out, here.c_str(), here.size() + 1);
    return out;
}
}
