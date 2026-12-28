// The PS5 title's host side (H145, PS5_PORT.md "Step 2"): what host/window.cpp is for the PC's window - the pad, the
// sound device, the display loop, where the files are - on the console. A user-mode title in its sandbox: it reads its
// data root, writes only its own folder (/data/nfshp2, else the drive), and touches nothing of the system.
//
// The console's own calls (klog, the pad, the sound output, the exit) are the title template's platform.c (MIT,
// ~/ps5dev/nfs_probe/ps5/src, compiled into this build unchanged: the code H144's probe ran on the console).
//
//   ps5_startup      first thing in main(): klog, the driver's commands, the folders, launch.ini -> the environment and
//                    the command line the PC's run would have had
//   open_window / run_window / poll_input   window.hpp's three, so host/main.cpp runs its window path as on the PC
//   ps5_thread_tune  every runtime thread (runtime/src/system.cpp thread_tune): IEEE float mode, its processor
//
// launch.ini (in the writable folder, else in the data root), one per line, # starts a comment:
//   NAME=value       an environment switch, as on the PC's command (NFS_MODE=modern, NFS_RT=1, PS2_MUTE=1 ..)
//   args=...         more command-line words (--replay <file> --replay-continue ..), split at spaces
#include "launch.hpp"
#include "window.hpp"

#include "platform.h"  // (the template's: say, the pad, the sound)
#include "ps2/flight.hpp"
#include "ps2/native.hpp"
#include "ps2/os.hpp"
#include "ps2/rt_stats.hpp"
#include "ps2/system.hpp"
#include "ps2/tick_clock.hpp"
#include "stretch.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/filio.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <vulkan/vulkan.h>  // (volk's, through the build's forced include)

extern "C" {
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);  // the RADV linked in
void ps5_fp_ieee(void);                                                    // ps5platform/fp.h
int scePthreadGetaffinity(pthread_t thread, std::uint64_t *mask);
int scePthreadSetaffinity(pthread_t thread, std::uint64_t mask);           // libkernel
std::int32_t sceKernelAvailableDirectMemorySize(std::int64_t from, std::int64_t to, std::size_t alignment, std::int64_t *start, std::size_t *available);
std::int32_t sceKernelAvailableFlexibleMemorySize(std::size_t *available);
std::int64_t sceKernelGetDirectMemorySize(void);
int sceKernelSendNotificationRequest(int, void *, std::size_t, int);
// platform.c: asks the shell to close the title, and waits. The only way out a title has: _Exit is a system call it may not make
// (boot 10: the Audit, done with everything, ended as "CRASHED: signal 12", SIGSYS)
[[noreturn]] void catchReturnFromMain(int status);
__attribute__((weak)) float ps2vk_gpu_picture_ms();                          // the GPU's last picture (gpu_timing)
__attribute__((weak)) void ps2vk_screen_refresh(double hz);                // the presenter's first guess of the screen's period
}

// (a measured run's copy to the drive, below: what is there now)
struct Synced { unsigned long long files = 0, bytes = 0, failed = 0; };
Synced title_sync();

namespace {

using Clock = std::chrono::steady_clock;

// the game's data, ours, the run folder, the logs: host/launch.cpp's (one start-up for the PC and the console)
using launch::g_root;
using launch::g_writable;
using launch::g_cwd;
using launch::g_logs;
bool g_frames_on = false;          // logs/ps5_frames.txt: one line per emulated frame (PS5_FRAME_LOG=0: none)
std::string g_title;             // NFS_TITLE: day / night (the stress titles), empty: the game
std::string g_drive_logs;        // the drive's logs folder of this title (nfshp2/logs[_<title>])
bool g_copy_out = false;         // a measured run: the logs are ours while it runs and copied to the drive at its end
int g_marks = -1;  // logs/ps5_boot.txt in the writable folder, and on the drive when it is there

bool is_dir(const std::string &p) {
    struct stat s{};
    return ::stat(p.c_str(), &s) == 0 && S_ISDIR(s.st_mode);
}
bool is_file(const std::string &p) {
    struct stat s{};
    return ::stat(p.c_str(), &s) == 0 && S_ISREG(s.st_mode);
}
bool make_dir(const std::string &p) { return ::mkdir(p.c_str(), 0777) == 0 || errno == EEXIST; }

// One line to klog and to <writable>/logs/ps5_boot.txt, written and synced before the step it names runs (as the probe's
// report): a run that dies leaves the last step it reached, with or without the log payload.
void mark(const char *format, ...) __attribute__((format(printf, 1, 2)));
void mark(const char *format, ...) {
    static const Clock::time_point start = Clock::now();
    char line[560];
    const int at = std::snprintf(line, 16, "%8.3f  ", std::chrono::duration<double>(Clock::now() - start).count());  // seconds since the title's start
    va_list args;
    va_start(args, format);
    std::vsnprintf(line + at, sizeof line - 1 - static_cast<std::size_t>(at), format, args);
    va_end(args);
    say("%s", line + at);
    std::strcat(line, "\n");
    if (g_marks >= 0 && ::write(g_marks, line, std::strlen(line)) > 0) ::fsync(g_marks);
}

// THE DRIVE IS SLOW AND THE GAME DOES NOT WAIT FOR IT (boot 6, 2026-12-15: frames of 1.5-3.7 s at every 120th frame - the
// frame log's fflush on the game thread, a write to the USB drive behind the log's fsync). What the game's threads log
// goes into memory; one thread of its own writes it to the drive four times a second and syncs it.
struct Later {
    std::mutex m;
    std::string text;
    int fd = -1;
    void add(const char *bytes, std::size_t n) {
        std::lock_guard lock(m);
        if (text.size() < (8u << 20)) text.append(bytes, n);  // (a drive that stopped answering: the rest is dropped)
    }
};
// (H151) THE GAME'S THREADS NEVER TOUCH A DISK: a log opened with fopen in the telemetry folder (host/launch.cpp's __wrap_fopen
// asks host_log_stream) is the write end of a pipe; a thread of ours takes what comes into memory, the writer thread puts it
// into the file. Boot 9: Day / Night nearly froze, the game's and the drawing thread inside writes.
struct Stream : Later {
    int in = -1;
};
std::mutex g_streams_lock;
std::vector<Stream *> g_streams;  // (never freed: a handful a run)
std::uint64_t g_all_cpus = 0;  // the processors the title was given (flight::thread_entry)
Later g_frames_later, g_log_later, g_telemetry_frames;  // (the last: PS2_FRAME_LOG, the PC's frame log - a stress title's telemetry)
std::atomic<bool> g_later_stop{false};
std::thread g_later_thread;
void later_write_all() {
    std::vector<Later *> all = {&g_frames_later, &g_log_later, &g_telemetry_frames};
    {
        std::lock_guard lock(g_streams_lock);
        all.insert(all.end(), g_streams.begin(), g_streams.end());
    }
    for (Later *l : all) {
        std::string out;
        {
            std::lock_guard lock(l->m);
            out.swap(l->text);
        }
        if (l->fd < 0 || out.empty()) continue;
        const auto start = std::chrono::steady_clock::now();
        for (std::size_t at = 0; at < out.size();) {
            const ssize_t n = ::write(l->fd, out.data() + at, out.size() - at);
            if (n <= 0) break;
            at += static_cast<std::size_t>(n);
        }
        ::fsync(l->fd);
        // (a slow write to the drive, noted in the log itself: does the drive stall while the game reads the disc from it?)
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (ms > 100.0) {
            char note[120];
            const int n = std::snprintf(note, sizeof note, "[ps5] a log write took %.0f ms (%zu bytes)\n", ms, out.size());
            g_log_later.add(note, static_cast<std::size_t>(n));
        }
    }
}
void later_start() {
    static bool started = false;
    if (started) return;
    started = true;
    g_later_thread = std::thread([] {
        for (int turn = 1; !g_later_stop.load(std::memory_order_relaxed); ++turn) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            later_write_all();
            // the memory left, every 5 s (H150 A1: does the game's use grow over a run?): the heap and the GPU's are direct memory
            if (turn % 20 == 0) {
                std::int64_t at = 0;
                std::size_t direct = 0, flexible = 0;
                sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x4000, &at, &direct);
                sceKernelAvailableFlexibleMemorySize(&flexible);
                char line[160];
                const int n = std::snprintf(line, sizeof line, "[memory] frame %llu: direct memory's largest free block %zu MB, flexible free %zu MB\n",
                                            static_cast<unsigned long long>(ps2::frames_run()), direct >> 20, flexible >> 20);
                g_log_later.add(line, static_cast<std::size_t>(n));
            }
        }
    });
}
void later_stop() {
    for (int wait = 0; wait < 100; ++wait) {  // (what is still in the pipes: at most a second)
        int left = 0;
        {
            std::lock_guard lock(g_streams_lock);
            for (const Stream *one : g_streams) {
                int n = 0;
                if (::ioctl(one->in, FIONREAD, &n) == 0) left += n;
            }
        }
        if (!left) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    g_later_stop.store(true);
    if (g_later_thread.joinable()) g_later_thread.join();
    later_write_all();
}

// The title's whole log (everything written through stderr: the runtime's and the game port's lines) copied into a
// file, beside its way to klog. A title may not dup2 (the console refuses it: the first boot's copy stayed empty), so -
// as the template's klog capture does - the STREAM stderr is moved to a pipe of ours; a thread hands each piece on to
// where the stream wrote before (the klog capture's pipe) and to the file, synced at most twice a second.
void copy_log_to(const std::string &file) {
    const int out = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) return;
    int ends[2];
    if (::pipe(ends) != 0) {
        ::close(out);
        return;
    }
    std::FILE *const stream = ::fdopen(ends[1], "w");
    if (!stream) {
        ::close(out), ::close(ends[0]), ::close(ends[1]);
        return;
    }
    std::setvbuf(stream, nullptr, _IOLBF, 0);
    std::fflush(stderr);
    const int before = ::fileno(stderr);
    stderr = stream;
    g_log_later.fd = out;
    later_start();
    std::thread([in = ends[0], before] {
        char piece[4096];
        for (;;) {
            const ssize_t n = ::read(in, piece, sizeof piece);
            if (n <= 0) break;
            if (before >= 0 && ::write(before, piece, static_cast<std::size_t>(n)) < 0) {}
            g_log_later.add(piece, static_cast<std::size_t>(n));  // (the drive's copy: the writer thread's)
        }
    }).detach();
}

std::FILE *log_stream(const char *path) {
    auto *one = new Stream;
    int ends[2];
    one->fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (one->fd < 0 || ::pipe(ends) != 0) return nullptr;  // (the caller opens the file itself)
    std::FILE *const f = ::fdopen(ends[1], "w");
    if (!f) return nullptr;
    one->in = ends[0];
    {
        std::lock_guard lock(g_streams_lock);
        g_streams.push_back(one);
    }
    later_start();
    std::thread([one] {
        char piece[8192];
        for (ssize_t n; (n = ::read(one->in, piece, sizeof piece)) > 0;) one->add(piece, static_cast<std::size_t>(n));
    }).detach();
    return f;
}

bool copy_file(const std::string &from, const std::string &to) {
    std::FILE *in = std::fopen(from.c_str(), "rb");
    if (!in) return false;
    std::FILE *out = std::fopen(to.c_str(), "wb");
    if (!out) {
        std::fclose(in);
        return false;
    }
    char piece[65536];
    std::size_t n;
    bool ok = true;
    while ((n = std::fread(piece, 1, sizeof piece, in)) > 0) ok = std::fwrite(piece, 1, n, out) == n && ok;
    std::fclose(in);
    return std::fclose(out) == 0 && ok;
}

std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    std::size_t at = 0;
    while (at < s.size() && (s[at] == ' ' || s[at] == '\t')) ++at;
    return s.substr(at);
}

void set_default(const char *name, const std::string &value) {
    if (ps2::os::env(name).empty()) ps2::os::set_env(name, value);
}


// --- the pad -----------------------------------------------------------------------------------------------------------
// The console's button numbers are the PS2 pad's from bit 1 up (L3 1, R3 2, Options = Start 3, the D-pad 4-7, L2 8, R2 9,
// L1 10, R1 11, Triangle 12, Circle 13, Cross 14, Square 15); the touch pad's click is Select (bit 0).
std::atomic<std::uint16_t> g_host_buttons{0};
std::atomic<std::uint64_t> g_edit_pad{0x0000808080800000ull};
std::atomic<bool> g_edit{false}, g_session{false}, g_free_cam{false}, g_capture{false}, g_race{false};
bool g_pad_open = false;

std::uint8_t stick(float v) { return static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(128.0f + v * 127.0f)), 0, 255)); }

void poll_pads() {
    if (!g_pad_open) return;
    struct pad first{};
    pad_poll(&first);
    const std::uint32_t players = pad_players();
    for (int port = 0; port < ps2::kHostPads && port < PAD_PLAYERS; ++port) {
        struct pad p{};
        const bool there = pad_player(port, &p) && (players & (1u << port));
        ps2::set_pad_connected(port, there);
        if (!there) continue;
        std::uint16_t pressed = static_cast<std::uint16_t>(p.held & 0xFFFEu);
        if (p.held & PAD_TOUCH_PAD) pressed |= 1u;
        const std::uint8_t lx = stick(p.left_x), ly = stick(p.left_y), rx = stick(p.right_x), ry = stick(p.right_y);
        const std::uint8_t l2 = static_cast<std::uint8_t>(std::clamp(p.l2 * 255.0f, 0.0f, 255.0f)), r2 = static_cast<std::uint8_t>(std::clamp(p.r2 * 255.0f, 0.0f, 255.0f));
        if (port == 0) {
            g_host_buttons.store(pressed, std::memory_order_relaxed);
            g_edit_pad.store(pressed | (static_cast<std::uint64_t>(lx) << 16) | (static_cast<std::uint64_t>(ly) << 24) | (static_cast<std::uint64_t>(rx) << 32) |
                                 (static_cast<std::uint64_t>(ry) << 40),
                             std::memory_order_relaxed);
            // the game sees a pad at rest while the port's own panels have it (set_pad_capture) or the editor runs
            if (g_capture.load(std::memory_order_relaxed) || g_edit.load(std::memory_order_relaxed)) {
                ps2::set_pad_pressure(8, 0, 0), ps2::set_pad_pressure(9, 0, 0), ps2::set_pad_buttons(0, 0);
                for (int a = 0; a < 4; ++a) ps2::set_pad_axis(a, 0x80, 0);
                continue;
            }
        }
        ps2::set_pad_pressure(8, l2, port);
        ps2::set_pad_pressure(9, r2, port);
        ps2::set_pad_buttons(pressed, port);
        ps2::set_pad_axis(0, rx, port);
        ps2::set_pad_axis(1, ry, port);
        ps2::set_pad_axis(2, lx, port);
        ps2::set_pad_axis(3, ly, port);
    }
    // rumble: the PS2 pad's large motor (0-255) and small motor (on / off); PS2_RUMBLE=0: none
    static const bool rumble_off = ps2::os::env("PS2_RUMBLE") == "0";
    if (!rumble_off) {
        static std::uint16_t last = 0;
        const std::uint16_t motors = ps2::pad_rumble(0);
        if (motors != last) {
            last = motors;
            pad_vibrate((motors >> 8) < 16 ? 0.0f : std::sqrt((motors >> 8) / 255.0f), (motors & 1u) ? 1.0f : 0.0f);
        }
    }
}

// --- the sound ---------------------------------------------------------------------------------------------------------
// The same pipe as the PC's (host/stretch.cpp): the game pushes 48 kHz stereo, the console's output thread asks for 256
// frames at a time (blocking in sceAudioOutOutput: that paces it).
ps2sound::SoundPipe *g_pipe = nullptr;
bool g_audio = false;

double audio_seconds() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

void audio_fill(std::int16_t *frames, int count, void *) {
    static const bool mute = ps2::os::env("PS2_MUTE") == "1";
    g_pipe->render(frames, static_cast<std::size_t>(count), audio_seconds());
    if (mute) std::memset(frames, 0, static_cast<std::size_t>(count) * 4);
}

// --- the game's clock --------------------------------------------------------------------------------------------------
// One emulated frame every 1/60 s of the console's clock, to a deadline: sleep until 1.5 ms before it, then spin (the
// probe: a sleep wakes ~100 us late). The PC's clock pacing (host/window.cpp clock_pace) without the sound-clock trim's
// screen following: the period is trimmed by up to 0.05 % to hold the sound queue at the pipe's target.
void pace() {
    const double nominal = 1.0 / ps2::field_hz();
    double seconds = nominal;
    if (g_audio) {
        const double trim = std::clamp((g_pipe->queued_ms() - g_pipe->target_ms()) / 100.0 * 0.0005, -0.0005, 0.0005);
        seconds = (1.0 + trim) * nominal;
        g_pipe->frame(audio_seconds());
        // the PC's guard (window.cpp clock_pace): more than a quarter second waiting - the game waits, a second at most
        const double started = audio_seconds();
        while (g_pipe->queued_ms() > 250.0 && audio_seconds() - started < 1.0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        g_pipe->note_wait(audio_seconds() - started);
        static std::uint64_t n = 0;
        if (++n % 600 == 0) {
            const ps2sound::PipeStats st = g_pipe->stats();
            std::fprintf(stderr, "[ps5] sound: %.0f ms waiting, tempo %.3f, pushed %llu played %llu silence %llu dropped %llu, ran dry %llu times\n", g_pipe->queued_ms(),
                         g_pipe->tempo(), static_cast<unsigned long long>(st.pushed), static_cast<unsigned long long>(st.played),
                         static_cast<unsigned long long>(st.silence), static_cast<unsigned long long>(st.dropped), static_cast<unsigned long long>(st.dry));
        }
    }
    const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
    static Clock::time_point next{}, last_release{};
    auto now = Clock::now();
    if (next == Clock::time_point{} || now - next > 2 * period) next = now;  // the first frame, or far behind: start again from now
    if (now < next - std::chrono::microseconds(1500)) std::this_thread::sleep_until(next - std::chrono::microseconds(1500));
    while ((now = Clock::now()) < next) std::this_thread::yield();
    Clock::time_point release = next;
    if (ps2::tick_clock::g_follow.load(std::memory_order_relaxed) && now - next > period / 10) {
        release = now;
        while (next + period <= now) next += period;
    }
    ps2::tick_clock::g_step_ns.store(last_release != Clock::time_point{} ? std::chrono::duration_cast<std::chrono::nanoseconds>(release - last_release).count() : 0,
                                     std::memory_order_relaxed);
    last_release = release;
    ps2::tick_clock::released(ps2::frame_count() + 1, release);
    next += period;
}

}  // namespace

// --- main()'s first call -------------------------------------------------------------------------------------------------
// Sets up the console side and gives main the command line of the PC's run. The words stay alive for the program's life.
// THE SWITCHES BEFORE ANYTHING READS THEM (boot 4, 2026-12-15: the race at 84 ms a frame with 2924 vector programs
// interpreted, the menus and the HUD in the left three quarters, no GT cars' looks - all one cause). Many switches are
// read by initialisers that run before main (native/compose.cpp `const bool g_enabled = getenv("NFS_NATIVE_REPLACE")`),
// and ps5_startup, first in main, set its defaults after them: the native drawing was OFF on the console. So the
// defaults and launch.ini's NAME=value lines go into the environment from .preinit_array, which the title's start code
// runs before every initialiser. C calls only: nothing of ours is constructed yet.
// (the switches before the initialisers: host/launch.cpp's .preinit_array, for the PC and the console alike)

namespace flight {  // (the flight recorder, below)
extern std::atomic<bool> g_on;
void add_self(const char *name, std::uintptr_t top);
void run(int over_ms);
}  // namespace flight

// The run before, out of the way: a logs folder's files moved into its prev/ (the files of the run before that go).
void set_aside(const std::string &folder) {
    DIR *d = ::opendir(folder.c_str());
    if (!d) return;
    std::vector<std::string> names;
    while (const dirent *e = ::readdir(d))
        if (e->d_name[0] != '.' && is_file(folder + "/" + e->d_name)) names.emplace_back(e->d_name);
    ::closedir(d);
    if (names.empty()) return;
    const std::string prev = folder + "/prev";
    if (DIR *p = ::opendir(prev.c_str())) {
        std::vector<std::string> old;
        while (const dirent *e = ::readdir(p))
            if (e->d_name[0] != '.') old.emplace_back(e->d_name);
        ::closedir(p);
        for (const std::string &name : old) ::unlink((prev + "/" + name).c_str());
    }
    make_dir(prev);
    for (const std::string &name : names) ::rename((folder + "/" + name).c_str(), (prev + "/" + name).c_str());
}

// The title's own copy at its end, without the payload: its logs and its telemetry folder to the drive's logs folder.
// copied.txt, written last, says it was whole.
Synced title_sync() {
    static std::map<std::string, unsigned long long> done;  // (file -> its bytes on the drive already)
    static char buffer[1 << 16];
    Synced total;
    std::vector<std::string> folders = {g_logs};
    if (const std::string t = ps2::os::env("NFS_TELEMETRY_DIR"); !t.empty()) folders.push_back(t);
    for (const std::string &from : folders) {
        DIR *d = ::opendir(from.c_str());
        if (!d) continue;
        std::vector<std::string> names;
        while (const dirent *e = ::readdir(d))
            if (e->d_name[0] != '.' && is_file(from + "/" + e->d_name)) names.emplace_back(e->d_name);
        ::closedir(d);
        for (const std::string &name : names) {
            const std::string source = from + "/" + name, target = g_drive_logs + "/" + name;
            struct stat st {};
            if (::stat(source.c_str(), &st) != 0) continue;
            unsigned long long &have = done[source];
            const unsigned long long size = static_cast<unsigned long long>(st.st_size);
            ++total.files, total.bytes += size;
            if (size == have) continue;
            const bool again = size < have;  // (a file made anew: from its start)
            const int in = ::open(source.c_str(), O_RDONLY);
            const int out = in >= 0 ? ::open(target.c_str(), O_WRONLY | O_CREAT | (again || !have ? O_TRUNC : 0), 0666) : -1;
            if (in < 0 || out < 0) {
                ++total.failed;
                if (in >= 0) ::close(in);
                continue;
            }
            if (again) have = 0;
            ::lseek(in, static_cast<off_t>(have), SEEK_SET), ::lseek(out, static_cast<off_t>(have), SEEK_SET);
            bool ok = true;
            for (ssize_t n; have < size && (n = ::read(in, buffer, sizeof buffer)) > 0;) {
                ok = ::write(out, buffer, static_cast<std::size_t>(n)) == n;
                if (!ok) break;
                have += static_cast<unsigned long long>(n);
            }
            if (!ok) ++total.failed;
            ::close(in);
            ::fsync(out), ::close(out);
        }
    }
    return total;
}
bool payload_alive() {
    struct stat st {};
    return ::stat("/data/nfshp2_log/alive.txt", &st) == 0 && ::time(nullptr) - st.st_mtime < 15;
}
void title_copy_out() {
    if (!g_copy_out) return;
    if (payload_alive()) return mark("the run's end: frame %llu; the log payload copies the logs", static_cast<unsigned long long>(ps2::frames_run()));
    make_dir("/mnt/usb0/nfshp2"), make_dir(g_drive_logs);
    mark("the run's end: frame %llu; the last of the logs and the telemetry to %s, then the title leaves", static_cast<unsigned long long>(ps2::frames_run()),
         g_drive_logs.c_str());
    std::fflush(nullptr);
    const Synced t = title_sync();
    if (std::FILE *f = std::fopen((g_drive_logs + "/copied.txt").c_str(), "w")) {
        std::fprintf(f, "%llu files, %llu bytes copied, %llu failed; the game's last frame %llu; the title leaves now\n", t.files, t.bytes, t.failed,
                     static_cast<unsigned long long>(ps2::frames_run()));
        std::fflush(f), ::fsync(fileno(f));
        std::fclose(f);
    }
}

extern "C" int host_audit(const char *file, const char *data);  // host/audit.cpp
// host/launch.cpp: a log of the telemetry folder opened for writing
extern "C" std::FILE *host_log_stream(const char *path) { return log_stream(path); }

extern "C" void ps5_startup(int *argc, char ***argv) {
    platform_init("NFS HP2");
    if (scePthreadGetaffinity(pthread_self(), &g_all_cpus) != 0) g_all_cpus = 0;  // (before any is pinned: thread_entry)
    ps5_fp_ieee();  // (the main thread; every runtime thread sets it in ps5_thread_tune)
    // WHICH TITLE (H147; the lead, 2026-12-15: "make sure it cleanly outputs logs to different corresponding folders"):
    // NFS_TITLE=day / night in a stress title's own /app0/launch.ini, none in the game - ours is /data/nfshp2[_<title>]
    // (card, caches, telemetry) and the drive's logs nfshp2/logs[_<title>], the run before moved into its prev/.
    g_title = ps2::os::env("NFS_TITLE");
    const std::string suffix = g_title.empty() ? std::string() : "_" + g_title;
    // ours: the first of these we can make a folder in
    // (2026-12-24) the title's own /download0 before the stick: logs written to the stick while the game runs stuttered (H151), and
    // host/launch.cpp's settings file takes the same order (the release package could not make /data/nfshp2 without ShadowMountPlus)
    // the release package (its installed game in /app0) never counts on /data (the lead: "it can no longer see the /data stuff"): its own
    // /download0 first - the settings file the same (host/launch.cpp); the development packages keep /data first
    const bool package = is_dir("/app0/data") && is_dir("/app0/disc");
    const char *const order[3] = {package ? "/download0/nfshp2" : "/data/nfshp2", package ? "/data/nfshp2" : "/download0/nfshp2", "/mnt/usb0/nfshp2"};
    for (const char *w : order)
        if (make_dir(std::string(w) + suffix) && make_dir(std::string(w) + suffix + "/logs")) {
            g_writable = std::string(w) + suffix;
            break;
        }
    // EVERY TITLE LOGS TO THE CONSOLE'S OWN DRIVE and never to the stick while it runs (H151; the lead, 2026-12-15: "make the
    // elf do much of the heavy lifting"): ps5/game/nfshp2_log.c, the payload started first, watches pid.txt's process and
    // copies the logs to the stick's nfshp2/logs[_<title>] when it has ended, however it ended. Without it (its alive.txt is
    // old) the title copies them itself as it leaves; a run that died without it is copied at the payload's next start.
    g_drive_logs = "/mnt/usb0/nfshp2/logs" + suffix;
    const std::string logs = g_writable.empty() ? std::string() : g_writable + "/logs";
    if (!logs.empty()) {
        set_aside(logs);
        g_marks = ::open((logs + "/ps5_boot.txt").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (std::FILE *f = std::fopen((logs + "/pid.txt").c_str(), "w")) std::fprintf(f, "%d\n", static_cast<int>(::getpid())), std::fclose(f);
        g_copy_out = g_writable.rfind("/mnt/usb0", 0) != 0;
    }
    mark("NFS HP2 native: the PS5 title starts; writable folder %s, logs in %s", g_writable.empty() ? "NONE" : g_writable.c_str(), logs.empty() ? "NONE" : logs.c_str());
    if (!logs.empty() && ps2::os::env("PS5_LOG_FILE") != "0") copy_log_to(logs + "/ps5_log.txt");
    g_logs = logs;
    // the game's data: inside the package (the real route: one package, nothing else to copy), else beside ours, else on
    // the drive (the development routes, with a code-only package). The data root is laid out AS THE PC'S WORKSPACE
    // (ps5/game/build.sh stages it): tools/ps2-native-recomp/games/nfshp2release/ (disc.iso, disc/SLUS_203.62, unpacked/),
    // track_editor/, tuning/, export/, event_editor/, <the workspace>/other_game_sources/exports/ - so every path the
    // game port builds (relative to the run folder tools/ps2-native-recomp, or under $HOME) is the PC's, unchanged
    // (the lead, 2026-12-15: "we are using the /mnt/usb0/ mount for the game files, so its better to hard code it instead
    // of it searching") THE GAME'S DATA IS THE DRIVE'S nfshp2/data - laid out as the PC's workspace (ps5/game/stage_data.py)
    const std::string kRun = "/tools/ps2-native-recomp", kGame = "games/nfshp2release/";
    // NFSHP2 Audit (NFS_AUDIT=1 in its launch.ini): no game - the library calls' answers (host/audit.cpp) beside its log, copied
    // to the stick's nfshp2/logs_audit as every title's, then back to the home screen
    if (ps2::os::env("NFS_AUDIT") == "1") {
        mark("the audit starts");
        const int bad = host_audit((logs + "/audit.txt").c_str(), "/data/nfshp2/data");
        mark("the audit ends: %s", bad ? "NOT WRITTEN" : "audit.txt and exact_math.txt written");
        later_stop(), title_copy_out();
        catchReturnFromMain(bad);
    }
    // (H151; the lead, 2026-12-15: "make the elf do much of the heavy lifting") ON THE CONSOLE'S OWN DRIVE: nfshp2_log.elf, loaded
    // before the titles, copies the stick's nfshp2/data here and puts the manifest last. Without it nothing is half-loaded: the
    // title says so and leaves
    // (2026-12-24) THE RELEASE'S ALL-IN-ONE PACKAGE: the installed game folder inside it - /app0/disc/<image>.iso and
    // /app0/data/, as the PC installers make it (PS5_CHECKLIST P2). The game runs from /app0 as the PC's Play.bat does from
    // its folder; the development route below (the drive's files copied by nfshp2_log.elf) when the package has none
    bool installed = false;
    if (is_dir("/app0/data") && is_dir("/app0/disc")) {
        g_root = "/app0";
        installed = true;
        // (2026-12-24, the lead's first boot of the release package: no events, no car fit, no snow icon - the cars alone) the data
        // folder as a whole path: the game's std::filesystem calls (exists, is_directory) go round the wrapped C calls that resolve
        // a relative path against our run folder (a title may not chdir), so "data/..." missed there (native/paths.cpp root())
        set_default("NFS_DATA_DIR", g_root + "/data/");
        mark("data root: the installed game inside the package (%s), its data %s", g_root.c_str(), ps2::os::env("NFS_DATA_DIR").c_str());
    } else
        g_root = "/data/nfshp2/data";
    if (!installed && !is_file(g_root + "/manifest.txt")) {
        mark("THE GAME'S FILES ARE NOT ON THE CONSOLE: no %s/manifest.txt (load nfshp2_log.elf with the USB drive in, wait for \"copy complete\")", g_root.c_str());
        struct {
            char unused[45];
            char message[3075];
        } note{};
        std::snprintf(note.message, sizeof note.message, "NFSHP2: the game files are not on the console yet. Load nfshp2_log.elf with the USB drive in and wait for \"copy complete\".");
        sceKernelSendNotificationRequest(0, &note, sizeof note, 0);
        std::this_thread::sleep_for(std::chrono::seconds(4));
        catchReturnFromMain(0);
    }
    if (!installed && !is_file(g_root + kRun + "/" + kGame + "disc.iso")) mark("THE GAME'S FILES ARE NOT WHOLE: %s%s/%sdisc.iso missing", g_root.c_str(), kRun.c_str(), kGame.c_str());
    mark("data root: %s", g_root.c_str());
    if (!g_writable.empty()) {
        make_dir(g_writable + "/cache");
        make_dir(g_writable + "/cache/radv");
        // the driver's shader cache and ours (pipelines, SPIR-V): /app0 is read-only, the driver switched its cache off there
        set_default("XDG_CACHE_HOME", g_writable + "/cache");
        set_default("MESA_SHADER_CACHE_DIR", g_writable + "/cache/radv");
    }
    // the game port finds its exports (the Modern mode's cars, rims, plates, tracks) under the workspace's 
    // other_game_sources/exports, as on the PC: the data root is that HOME here (Original mode reads none of it)
    set_default("HOME", g_root.empty() ? g_writable : g_root);
    // the run folder. A title may not chdir (the first boot: EPERM, and every relative path then failed with EINVAL -
    // the menus' panels, the tuning, the events, the new tracks; a std::filesystem call on one ended the game): the
    // folder is OURS - the path calls below resolve relative paths against it (g_cwd)
    if (!g_root.empty()) g_cwd = installed ? g_root : g_root + kRun;   // (installed: data/ beside it, as the PC game's folder)
    mark("run folder (ours, not the system's): %s; files written under the data root go to %s/files", g_cwd.c_str(), g_writable.c_str());
    // the memory card's side files (the Modern cars' list and order, the events' progress: beside the card on the PC):
    // the package's copies the first time
    // (once: the first boot's build made a card without them, so a side file that is there is replaced that one time)
    if (!g_root.empty() && !g_writable.empty()) {
        const std::string done = g_writable + "/seeded.txt";
        const bool first = !is_file(done);
        for (const char *side : {".newcars", ".carorder", ".events", ".custom"}) {
            const std::string from = g_root + "/seed/nfshp2release.ps2" + side, to = g_writable + "/nfshp2release.ps2" + side;
            if (is_file(from) && (first || !is_file(to))) mark("%s: %s", to.c_str(), copy_file(from, to) ? "the data folder's copy" : "COPY FAILED");
        }
        if (first)
            if (std::FILE *f = std::fopen(done.c_str(), "w")) std::fputs("the memory card's side files were copied from the data folder's seed/ once\n", f), std::fclose(f);
    }
    // the switches were set by host/launch.cpp before the initialisers (the console's defaults, launch.ini, Modern forced)
    mark("the switches before the initialisers: %s; NFS_NATIVE_REPLACE=%s", ps2::os::env("PS5_EARLY_ENV") == "1" ? "set" : "NOT SET (.preinit_array did not run)", ps2::os::env("NFS_NATIVE_REPLACE").c_str());
    if (const std::string file = ps2::os::env("PS2_FRAME_LOG"); !file.empty()) {
        g_telemetry_frames.fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (g_telemetry_frames.fd >= 0) {
            const char *const head = "frame wall_ms cpu_ms wait_window_ms wait_sound_ms shapes interpreted audio_ms\n";
            g_telemetry_frames.add(head, std::strlen(head));
            later_start();
        }
    }
    // while the port is being brought up: the frames' times (wall, CPU, waits) and the slow steps, into the logs
    if (!g_logs.empty() && ps2::os::env("PS5_FRAME_LOG") != "0") {
        g_frames_later.fd = ::open((g_logs + "/ps5_frames.txt").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        g_frames_on = g_frames_later.fd >= 0;
        if (g_frames_on) {
            const char *const head = "# frame  wall_ms (since the last frame's end)  game_cpu_ms (the game thread)  present_wait_ms  clock_wait_ms  sound_ms  shapes  vu1_interpreted (vector programs run by the slow interpreter)  drawing_busy_ms  submits  driver_ms  driver_cpu_ms (the drawing thread's last picture: its busy time, its vkQueueSubmit2 calls, their wall and CPU time)  gpu_ms (its last picture's)\n";
            g_frames_later.add(head, std::strlen(head));
            later_start();
        }
    }
    // the flight recorder (PS5_FLIGHT=<ms>, 30; 0: off): where every thread is while a frame is slow
    if (const std::string v = ps2::os::env("PS5_FLIGHT"); !g_logs.empty() && v != "0") {
        flight::g_on.store(true);
        flight::add_self("main", reinterpret_cast<std::uintptr_t>(&argc));
        std::thread(flight::run, std::atoi(v.c_str()) > 1 ? std::atoi(v.c_str()) : 30).detach();
    }
    // the command line: host/launch.cpp's, the same as the PC's in the console's conditions (and the start-up report on its timer)
    launch::finish_command(argc, argv, nullptr, 0);
    std::string all;
    for (int i = 0; i < *argc; ++i) all += std::string((*argv)[i]) + " ";
    mark("command: %s", all.c_str());
    mark("the driver's commands (volk)");
    volkInitializeCustom(vk_icdGetInstanceProcAddr);
}

// Every runtime thread as it starts (who: 0 the game, 1 the vector units, 2 drawing): the PC's IEEE float mode - PS2 float
// results depend on it - and its processor. H144's probe: 13 processors, 0-7 one group (pairs 0-1, 2-3, 4-5, 6-7 are one
// core's two threads), a hand-off across the 7 | 8 line costs 8 times one inside. The game 0, drawing 2, the vector
// units 4: three cores of the first group. PS5_PIN=0: no pinning. (Worker pools: step 3's job system.)
// --- the flight recorder (the lead, 2026-12-14: "why not implement the flight recorder as well?") -----------------------
// host/window.cpp's `flight` for the console, where there is no /proc and no backtrace(): every thread of ours is known
// from its start (pthread_create is bound to ours at link, which calls the platform's: ps5/game/link.sh), a thread of its own asks the busy ones
// (the game, drawing and vector-unit threads, and any whose samples move) for their stack 500 times a second
// (PS5_FLIGHT_HZ; a waiting one every 32nd time) - a signal (SIGUSR2), the handler keeps the time, the interrupted address and up to 23 return
// addresses (the frame pointers' chain inside the thread's own stack: the build keeps them) in a ring, no names, no
// file. A frame after 400 that took over PS5_FLIGHT ms (30; 0: no recorder) writes the samples from 30 ms before it to
// its end into logs/flight_f<frame>_<f|s|g>.txt (5 per phase and trigger, 60 a run) with the threads' names and CPU shares and one known
// address (ps5_startup: scripts/ps5_flight_report.py names the rest from build/native-nfshp2release-ps5/link/llvm-pie.elf).
// A thread that does not answer for two turns is inside the kernel (waiting, or in a call): a `k` line says so.
extern "C" int ps5p_wrap_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);  // (the platform's, renamed at link)
namespace flight {
constexpr int kDepth = 24, kThreads = 96;
constexpr std::uint32_t kSlots = 1u << 16;
struct Sample {
    std::atomic<std::uint32_t> ready{0};
    std::int32_t thread = 0, count = 0;
    std::int64_t ns = 0;
    std::uintptr_t pc[kDepth];
};
struct Thread {
    std::atomic<std::uint32_t> live{0}, answers{0};
    pthread_t handle{};
    std::uintptr_t top = 0;  // the stack's highest address we walk to
    char name[24] = {};
    std::int64_t cpu_ns = 0;   // (the recorder's own)
    double share = 0;          // of a core, in the last second
    bool busy = true;
    std::uint32_t asked = 0, silent = 0;
    // (boot 3, 2026-12-14: pthread_getcpuclockid gives every thread the same clock on the console, so "busy" cannot come
    // from the CPU clocks) a thread whose samples keep the same place is waiting there: `same` counts them in a row
    std::atomic<std::uintptr_t> last_pc{0};
    std::atomic<std::uint32_t> same{0};
    bool always = false;  // the game, drawing and vector-unit threads: asked every time
};
Sample *g_ring = nullptr;
std::atomic<std::uint32_t> g_next{0};
Thread g_threads[kThreads];
std::atomic<int> g_count{0};
std::atomic<bool> g_on{false};

std::int64_t now_ns() {
    timespec t{};
    ::clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::int64_t>(t.tv_sec) * 1000000000ll + t.tv_nsec;
}

int self_index() {
    const pthread_t self = pthread_self();
    const int n = g_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_threads[i].live.load(std::memory_order_relaxed) && pthread_equal(g_threads[i].handle, self)) return i;
    return -1;
}

// the calling thread joins the list (top: an address in its first frame); a name given later replaces the number
void add_self(const char *name, std::uintptr_t top) {
    int i = self_index();
    if (i < 0) {
        i = g_count.fetch_add(1, std::memory_order_acq_rel);
        if (i >= kThreads) return void(g_count.store(kThreads));
        g_threads[i].handle = pthread_self(), g_threads[i].top = top;
        std::snprintf(g_threads[i].name, sizeof g_threads[i].name, "thread%d", i);
        g_threads[i].live.store(1, std::memory_order_release);
    }
    if (name) std::snprintf(g_threads[i].name, sizeof g_threads[i].name, "%s", name);
}

void on_sample(int, siginfo_t *, void *context) {
    const int saved = errno;
    const int i = self_index();
    if (i >= 0 && g_ring) {
        const ucontext_t *uc = static_cast<const ucontext_t *>(context);
        const std::uintptr_t sp = static_cast<std::uintptr_t>(uc->uc_mcontext.mc_rsp), top = g_threads[i].top;
        std::uintptr_t fp = static_cast<std::uintptr_t>(uc->uc_mcontext.mc_rbp);
        Sample &s = g_ring[g_next.fetch_add(1, std::memory_order_relaxed) & (kSlots - 1)];
        s.ready.store(0, std::memory_order_relaxed);
        s.thread = i, s.ns = now_ns();
        int n = 0;
        s.pc[n++] = static_cast<std::uintptr_t>(uc->uc_mcontext.mc_rip);
        // (only inside this thread's stack, upwards: code without frame pointers ends the walk, it cannot leave the stack)
        // (top - fp, not fp + 16: code without frame pointers keeps any number in rbp, and -8 wrapped round to pass the
        // test and read address 0 - both stress titles' crash, 2026-12-15)
        while (n < kDepth && fp >= sp && fp < top && top - fp >= 16 && (fp & 7) == 0) {
            const std::uintptr_t *frame = reinterpret_cast<const std::uintptr_t *>(fp);
            if (frame[1] < 0x1000) break;
            s.pc[n++] = frame[1];
            if (frame[0] <= fp) break;
            fp = frame[0];
        }
        s.count = n;
        s.ready.store(1, std::memory_order_release);
        if (g_threads[i].last_pc.exchange(s.pc[0], std::memory_order_relaxed) == s.pc[0]) g_threads[i].same.fetch_add(1, std::memory_order_relaxed);
        else g_threads[i].same.store(0, std::memory_order_relaxed);
        g_threads[i].answers.fetch_add(1, std::memory_order_release);
    }
    errno = saved;
}

// (the master's extension, 2026-12-14: ps2/flight.hpp's events beside the stacks, more triggers, a verdict per catch and a
// summary - host/window.cpp's, with what the console has: no page-fault counts, no core clocks, no pokes)
struct Window {
    double alloc_ms = 0, gpu_max = 0, wait_window = 0, frame_max = 0;
    double drawing_max = 0, driver_ms = 0;  // (H149) the drawing thread's busiest picture and the driver's part of it
    bool late = false;     // the trigger was a late picture on the screen
    int game_samples = 0, game_kernel = 0, game_outside = 0;  // (outside: not in our program - a system library)
    std::string alloc_what, gpu_kind;
};
std::string verdict(const Window &w, double frame_ms, double gpu_budget) {
    char text[200];
    if (w.alloc_ms >= 0.3 * frame_ms) std::snprintf(text, sizeof text, "driver allocation (%.0f ms: %s)", w.alloc_ms, w.alloc_what.c_str());
    else if (w.game_samples && w.game_kernel * 4 >= w.game_samples)
        std::snprintf(text, sizeof text, "game thread held by the kernel (%d of %d times no answer)", w.game_kernel, w.game_samples);
    else if (w.drawing_max > 16.7)
        std::snprintf(text, sizeof text, "drawing thread over the refresh (%.1f ms: ours %.1f, the driver's submits %.1f)", w.drawing_max, w.drawing_max - w.driver_ms, w.driver_ms);
    else if (w.late && w.frame_max > 0 && w.frame_max < 0.75 * frame_ms && w.gpu_max <= gpu_budget)
        std::snprintf(text, sizeof text, "the presenter missed a refresh (frames %.1f ms at most, GPU %.1f ms - both on time)", w.frame_max, w.gpu_max);
    else if (w.game_samples >= 4 && w.game_outside * 2 >= w.game_samples)
        std::snprintf(text, sizeof text, "game thread mostly waiting (%d of %d samples outside our code)", w.game_outside, w.game_samples);
    else if (w.wait_window >= 0.5 * frame_ms && w.gpu_max > gpu_budget) std::snprintf(text, sizeof text, "GPU over budget (%.1f ms, %s)", w.gpu_max, w.gpu_kind.c_str());
    else if (w.wait_window >= 0.5 * frame_ms) std::snprintf(text, sizeof text, "game waited for the render / present side (%.0f ms)", w.wait_window);
    else if (w.gpu_max > gpu_budget) std::snprintf(text, sizeof text, "GPU over budget (%.1f ms, %s)", w.gpu_max, w.gpu_kind.c_str());
    else std::snprintf(text, sizeof text, "game thread's own work");
    return text;
}

std::atomic<int> g_game{-1};  // the emulation thread's number in the list

std::string g_last_dump;  // the last dump's name (the recorder's thread only)
// The catches stay in memory (H151: a file at every slow frame made more slow frames, 89 in Day's run): the kept ones are written
// once a minute and at the end, on the recorder's own thread, to the console's own drive
std::mutex g_catches_lock;
std::map<std::string, std::string> g_catches;  // name -> text
bool g_catches_new = false;
struct Text {
    std::string all;
    void put(const char *format, ...) __attribute__((format(printf, 2, 3))) {
        char line[512];
        va_list args;
        va_start(args, format);
        const int n = std::vsnprintf(line, sizeof line, format, args);
        va_end(args);
        if (n > 0) all.append(line, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof line - 1));
    }
};
void write_catches() {
    std::map<std::string, std::string> now;
    {
        std::lock_guard lock(g_catches_lock);
        if (!g_catches_new) return;
        now = g_catches, g_catches_new = false;
    }
    static std::map<std::string, std::size_t> there;  // (what the folder has)
    for (auto it = there.begin(); it != there.end();)
        if (!now.count(it->first)) ::unlink((g_logs + "/" + it->first).c_str()), it = there.erase(it);
        else ++it;
    for (const auto &[name, text] : now) {
        if (name != "flight_summary.txt" && there.count(name)) continue;
        if (std::FILE *f = std::fopen((g_logs + "/" + name).c_str(), "w")) std::fwrite(text.data(), 1, text.size(), f), std::fclose(f), there[name] = text.size();
    }
}
std::string dump(std::uint64_t frame, std::int64_t from_ns, std::int64_t to_ns, double frame_ms, const char *reason, double gpu_budget) {
    char path[300];
    std::snprintf(path, sizeof path, "flight_f%06llu_%c.txt", static_cast<unsigned long long>(frame),
                  std::strstr(reason, "late") ? 's' : std::strstr(reason, "GPU") ? 'g' : 'f');  // (f: a long frame, s: late on the screen, g: GPU)
    Text text, *const f = &text;
    g_last_dump = path;
    f->put("# flight recorder (PS5): frame %llu took %.1f ms; samples from 30 ms before it to its end; times in ms from the frame's start\n",
                 static_cast<unsigned long long>(frame), frame_ms);
    f->put("# trigger: %s\n# phase: %s\n", reason, ps2::flight::phase());
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(static_cast<void (*)(int *, char ***)>(&ps5_startup));
    f->put("base %llx ps5_startup\n", static_cast<unsigned long long>(base));
    const int n = g_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_threads[i].live.load()) f->put("thread %d %s %s %.0f%%\n", i, g_threads[i].busy ? "busy" : "idle", g_threads[i].name, g_threads[i].share * 100.0);
    const std::int64_t start = to_ns - static_cast<std::int64_t>(frame_ms * 1e6);
    const int game = g_game.load(std::memory_order_relaxed);
    Window w;
    w.late = std::strstr(reason, "late") != nullptr;
    std::vector<std::pair<std::uintptr_t, int>> leaves;  // the game thread's samples by where they were
    int written = 0;
    const std::uint32_t head = g_next.load(std::memory_order_relaxed);
    for (std::uint32_t k = 0; k < kSlots; ++k) {
        const Sample &s = g_ring[(head + k) & (kSlots - 1)];  // oldest first
        if (!s.ready.load(std::memory_order_acquire) || s.ns < from_ns || s.ns > to_ns) continue;
        if (s.count < 0) {
            f->put("k %.2f %d in-the-kernel\n", static_cast<double>(s.ns - start) / 1e6, s.thread);
        } else {
            f->put("s %.2f %d", static_cast<double>(s.ns - start) / 1e6, s.thread);
            for (int i = 0; i < s.count && i < kDepth; ++i) f->put(" %llx", static_cast<unsigned long long>(s.pc[i]));
            f->put("\n");
        }
        ++written;
        if (s.thread != game || s.ns < start) continue;
        ++w.game_samples;
        if (s.count < 0) { ++w.game_kernel; continue; }
        const std::uintptr_t at = s.pc[0];
        // (our program is one piece of under 1 GB around ps5_startup; the system's libraries are mapped elsewhere)
        if ((at > base ? at - base : base - at) > (1ull << 30)) ++w.game_outside;
        bool found = false;
        for (auto &[pc, count] : leaves)
            if (pc == at) ++count, found = true;
        if (!found) leaves.emplace_back(at, 1);
    }
    struct Ctx {
        Text *f;
        std::int64_t start;
        Window *w;
        int events = 0;
    } ctx{f, start, &w, 0};
    ps2::flight::each(from_ns, to_ns, [](const ps2::flight::Event &e, void *p) {
        Ctx &c = *static_cast<Ctx *>(p);
        c.f->put("e %.2f %d %s %.3f %.3f %s\n", static_cast<double>(e.ns - c.start) / 1e6, e.tid, ps2::flight::channel_name(e.channel), e.a, e.b, e.tag[0] ? e.tag : "-");
        ++c.events;
        if (e.ns < c.start) return;  // (the verdict reads the slow frame itself, not the 30 ms before it)
        Window &w = *c.w;
        switch (e.channel) {
            case ps2::flight::kAlloc: w.alloc_ms += e.a; if (w.alloc_what.empty()) w.alloc_what = e.tag; break;
            case ps2::flight::kGpuPicture: if (e.a > w.gpu_max) w.gpu_max = e.a, w.gpu_kind = e.tag[0] ? e.tag : "?"; break;
            case ps2::flight::kDrawing: if (e.a > w.drawing_max) w.drawing_max = e.a, w.driver_ms = e.b; break;
            case ps2::flight::kFrame: w.wait_window = std::max(w.wait_window, e.b), w.frame_max = std::max(w.frame_max, e.a); break;
            default: break;
        }
    }, &ctx);
    const std::string why = verdict(w, frame_ms, gpu_budget);
    f->put("# verdict: %s\n", why.c_str());
    std::sort(leaves.begin(), leaves.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    for (std::size_t i = 0; i < leaves.size() && i < 5; ++i)  // (ps5_flight_report.py names them)
        f->put("# game thread hot %llx %d of %d samples\n", static_cast<unsigned long long>(leaves[i].first), leaves[i].second, w.game_samples);
    {
        std::lock_guard lock(g_catches_lock);
        g_catches[path] = std::move(text.all), g_catches_new = true;
    }
    std::fprintf(stderr, "[flight] frame %llu (%s, %.1f ms, %s): %s - %d samples, %d events in %s\n", static_cast<unsigned long long>(frame), reason, frame_ms,
                 ps2::flight::phase(), why.c_str(), written, ctx.events, path);
    return why;
}

void run(int over_ms) {
    add_self("flight", reinterpret_cast<std::uintptr_t>(&over_ms));
    const int me = self_index();
    g_ring = new Sample[kSlots];
    struct sigaction action {};
    action.sa_sigaction = on_sample;
    action.sa_flags = SA_RESTART | SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    const bool signals = sigaction(SIGUSR2, &action, nullptr) == 0;
    if (!signals) mark("flight recorder: no signal handler (errno %d): the events only, no stacks", errno);
    const std::string hz_env = ps2::os::env("PS5_FLIGHT_HZ");
    const int hz = !hz_env.empty() ? std::clamp(std::atoi(hz_env.c_str()), 50, 2000) : 500;
    mark("flight recorder: the busy threads' stacks %d times a second and the runtime's events, written for a frame over %d ms, a late picture or a picture's GPU work over budget (logs/flight_f*.txt, flight_summary.txt)", hz, over_ms);
    // (a signal can end a thread's wait inside a system library early; boot 3 asked all 16 threads 500 times a second
    // for 27 s in the menus without harm)
    const bool idle = ps2::os::env("PS5_FLIGHT_IDLE") != "0";
    ps2::flight::start();  // the event ring (ps2/flight.hpp): the runtime's and the port's channels from now on
    const double gpu_budget = [] { const std::string v = ps2::os::env("PS5_FLIGHT_GPU_MS"); return !v.empty() ? std::atof(v.c_str()) : 33.4; }();
    std::map<std::string, int> verdicts, per_kind;  // the run's summary; the catches so far per phase and trigger
    const auto record = [&](std::uint64_t frame, std::int64_t from, std::int64_t to, double ms, const char *reason) {
        const std::string why = dump(frame, from, to, ms, reason, gpu_budget);
        if (why.empty()) return;
        ++verdicts[std::string(ps2::flight::phase()) + ": " + why.substr(0, why.find(" ("))];
        std::vector<std::pair<int, std::string>> rows;  // the run's list so far, most first
        for (const auto &[text, count] : verdicts) rows.emplace_back(count, text);
        std::sort(rows.rbegin(), rows.rend());
        Text f;
        f.put("# flight recorder (PS5): what the slow frames were, most first (flight_f*.txt hold each)\n");
        for (const auto &[count, text] : rows) f.put("%4d  %s\n", count, text.c_str());
        std::lock_guard lock(g_catches_lock);
        g_catches["flight_summary.txt"] = std::move(f.all), g_catches_new = true;
    };
    // in every phase (boot, menus, loading, the race): the 5 WORST catches per phase and trigger are kept (boot 6: the
    // quota was used up by frame 4261 and the 3.7 s frame at 8401 was missed) - a catch longer than the mildest kept one
    // takes its place and that one's file goes; 1 s apart, 300 written a run
    std::int64_t last_dump = 0;
    std::map<std::string, std::vector<std::pair<double, std::string>>> kept;
    const auto mildest = [](std::vector<std::pair<double, std::string>> &v) { return std::min_element(v.begin(), v.end()); };
    const auto may = [&](int kind, std::int64_t now, double ms) {
        if (now - last_dump <= 1000000000ll) return false;
        auto &v = kept[std::string(ps2::flight::phase()) + char('0' + kind)];
        return v.size() < 5 || ms > mildest(v)->first;
    };
    const auto count = [&](int kind, double ms) {
        ++per_kind[std::string(ps2::flight::phase()) + char('0' + kind)];
        auto &v = kept[std::string(ps2::flight::phase()) + char('0' + kind)];
        v.emplace_back(ms, g_last_dump);
        if (v.size() > 5) {
            const auto out = mildest(v);
            {
                std::lock_guard lock(g_catches_lock);
                g_catches.erase(out->second), g_catches_new = true;
            }
            v.erase(out);
        }
    };
    const char *phase_was = nullptr;
    std::vector<double> gaps;  // the recent new pictures' spacing: a picture is late past 1.6 x its median (and <ms>)
    std::int64_t listed = now_ns(), frame_since = listed, next = listed, scanned = listed, last_new_picture = 0;
    std::uint64_t seen = ps2::frames_run(), refused = 0, sent = 0;
    int dumps = 0, told = 0;
    for (unsigned tick = 0;; ++tick) {
        next += 1000000000ll / hz;
        const std::int64_t now = now_ns();
        if (next > now) std::this_thread::sleep_for(std::chrono::nanoseconds(next - now));
        else next = now;
        const int n = g_count.load(std::memory_order_acquire);
        for (int i = 0; signals && i < n; ++i) {
            Thread &t = g_threads[i];
            // busy: its last 8 samples were not all at one place (a waiting thread is looked at again every 32nd time, 16 a
            // second, to see it start working; PS5_FLIGHT_IDLE=0: never)
            t.busy = t.always || t.same.load(std::memory_order_relaxed) < 8;
            if (i == me || !t.live.load(std::memory_order_acquire) || !(t.busy || (idle && (tick & 31u) == 0))) continue;
            if (t.answers.load(std::memory_order_acquire) >= t.asked) {
                if (pthread_kill(t.handle, SIGUSR2) == 0) ++t.asked, ++sent;
                else ++refused;
                t.silent = 0;
            } else if (++t.silent >= 2 && t.busy) {
                Sample &s = g_ring[g_next.fetch_add(1, std::memory_order_relaxed) & (kSlots - 1)];
                s.ready.store(0, std::memory_order_relaxed);
                s.thread = i, s.ns = now_ns(), s.count = -1;
                s.ready.store(1, std::memory_order_release);
            }
        }
        const std::int64_t at = now_ns();
        const std::uint64_t frame = ps2::frames_run();
        if (frame != seen) {
            const double ms = static_cast<double>(at - frame_since) / 1e6;
            if (ms > over_ms && dumps < 300 && may(0, at, ms)) ++dumps, last_dump = at, record(seen, frame_since - 30000000ll, at, ms, "a long frame"), count(0, ms), next = now_ns();
            seen = frame, frame_since = at;
        }
        if ((tick & 7u) == 0) {
            if (const char *now_phase = ps2::flight::phase(); now_phase != phase_was) {  // (a mark on the time line: the game changed phase)
                ps2::flight::note(ps2::flight::kMark, static_cast<double>(seen), 0, now_phase);
                phase_was = now_phase;
            }
            // the other triggers, from the events since the last look: a NEW picture on the screen later than <ms> (and 1.6 x
            // the usual spacing) after the one before; a picture's GPU work over PS5_FLIGHT_GPU_MS (33.4)
            std::vector<double> sorted_gaps = gaps;
            std::sort(sorted_gaps.begin(), sorted_gaps.end());
            const double median = sorted_gaps.empty() ? 0.0 : sorted_gaps[sorted_gaps.size() / 2];
            struct Look {
                std::int64_t *last_new;
                std::vector<double> *gaps;
                double over, budget;
                std::int64_t late_at = 0, gpu_at = 0;
                double late_ms = 0, gpu_ms = 0;
            } look{&last_new_picture, &gaps, std::max(static_cast<double>(over_ms), 1.6 * median), gpu_budget};
            ps2::flight::each(scanned + 1, at, [](const ps2::flight::Event &e, void *p) {
                Look &l = *static_cast<Look *>(p);
                if (e.channel == ps2::flight::kPresent && e.b == 0.0) {
                    if (*l.last_new) {
                        const double gap = static_cast<double>(e.ns - *l.last_new) / 1e6;
                        if (gap > l.over && gap > l.late_ms) l.late_ms = gap, l.late_at = e.ns;
                        l.gaps->push_back(gap);
                        if (l.gaps->size() > 240) l.gaps->erase(l.gaps->begin());
                    }
                    *l.last_new = e.ns;
                } else if (e.channel == ps2::flight::kGpuPicture && e.a > l.budget && e.a > l.gpu_ms) {
                    l.gpu_ms = e.a, l.gpu_at = e.ns;
                }
            }, &look);
            scanned = at;
            if (dumps < 300 && look.late_at && may(1, at, look.late_ms))
                ++dumps, last_dump = at,
                    record(seen, look.late_at - static_cast<std::int64_t>(look.late_ms * 1e6) - 30000000ll, look.late_at, look.late_ms, "a late picture on the screen"), count(1, look.late_ms), next = now_ns();
            else if (dumps < 300 && look.gpu_at && may(2, at, look.gpu_ms))
                ++dumps, last_dump = at,
                    record(seen, look.gpu_at - static_cast<std::int64_t>(look.gpu_ms * 1e6) - 30000000ll, look.gpu_at, look.gpu_ms, "a picture's GPU work over budget"), count(2, look.gpu_ms), next = now_ns();
        }
        if (static std::int64_t written = at; at - written > 60000000000ll) written = at, write_catches(), next = now_ns();
        if (at - listed > 1000000000ll) {  // each thread's share of a core in the last second
            const double seconds = static_cast<double>(at - listed) / 1e9;
            std::string line;
            for (int i = 0; i < n; ++i) {
                Thread &t = g_threads[i];
                if (!t.live.load(std::memory_order_acquire)) continue;
                clockid_t id{};
                timespec used{};
                if (pthread_getcpuclockid(t.handle, &id) != 0 || ::clock_gettime(id, &used) != 0) continue;
                const std::int64_t ns = static_cast<std::int64_t>(used.tv_sec) * 1000000000ll + used.tv_nsec;
                t.share = static_cast<double>(ns - t.cpu_ns) / 1e9 / seconds, t.cpu_ns = ns;
                if (t.share > 0.05) {
                    char one[48];
                    std::snprintf(one, sizeof one, " %s %.0f%%", t.name, t.share * 100.0);
                    line += one;
                }
            }
            listed = at;
            if (++told % 10 == 0)
                std::fprintf(stderr, "[flight] %s, threads over 5 %% of a core:%s (%d threads, %llu samples asked, %llu refused)\n", ps2::flight::phase(), line.c_str(), n,
                             static_cast<unsigned long long>(sent), static_cast<unsigned long long>(refused));
        }
    }
}

struct Start {
    void *(*entry)(void *);
    void *argument;
};
// A new thread has its creator's processors (FreeBSD's rule): the encode stage, the parallel encode's workers and the driver's
// threads are made by the drawing thread, which is kept on processor 2 - they would all share it. Each starts with the
// title's own set (the main thread's at start) and the PC's float mode; one that had less is told in the log.
void *thread_entry(void *box) {
    ps5_fp_ieee();
    if (std::uint64_t mine = 0; g_all_cpus && scePthreadGetaffinity(pthread_self(), &mine) == 0 && mine != g_all_cpus) {
        const int r = scePthreadSetaffinity(pthread_self(), g_all_cpus);
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 40) say("a new thread had its creator's processors %llx: now %llx (%s)", static_cast<unsigned long long>(mine), static_cast<unsigned long long>(g_all_cpus), r == 0 ? "ok" : "refused");
    }
    Start start = *static_cast<Start *>(box);
    delete static_cast<Start *>(box);
    if (g_on.load(std::memory_order_acquire)) add_self(nullptr, reinterpret_cast<std::uintptr_t>(&start));
    void *result = start.entry(start.argument);
    if (const int i = self_index(); i >= 0) g_threads[i].live.store(0, std::memory_order_release);
    return result;
}
}  // namespace flight

// ps2/flight.hpp's events carry the same thread numbers as the stacks (runtime/src/flight.cpp asks)
extern "C" int ps2_flight_thread_id() { return std::max(0, flight::self_index()); }

extern "C" int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attributes, void *(*entry)(void *), void *argument) {
    return ps5p_wrap_pthread_create(thread, attributes, flight::thread_entry, new flight::Start{entry, argument});
}

extern "C" void ps5_thread_tune(int who) {
    ps5_fp_ieee();
    static const bool pin = ps2::os::env("PS5_PIN") != "0";
    static const int kCpu[3] = {0, 4, 2};
    if (who >= 0 && who <= 2 && flight::g_on.load()) flight::add_self(who == 0 ? "game" : who == 1 ? "vu" : "drawing", reinterpret_cast<std::uintptr_t>(&who));
    if (who >= 0 && who <= 2 && flight::g_on.load())
        if (const int i = flight::self_index(); i >= 0) flight::g_threads[i].always = true;
    if (who == 0 && flight::g_on.load()) flight::g_game.store(flight::self_index());
    if (!pin || who < 0 || who > 2) return;
    const int r = scePthreadSetaffinity(pthread_self(), 1ull << kCpu[who]);
    say("thread %d (%s): processor %d (%s)", who, who == 0 ? "game" : who == 1 ? "vector units" : "drawing", kCpu[who], r == 0 ? "ok" : "refused");
}

// --- window.hpp ----------------------------------------------------------------------------------------------------------
bool open_window(bool) {
    mark("pad");
    g_pad_open = pad_open();
    mark("pad: %s", g_pad_open ? "open" : "none");
    mark("sound");
    static ps2sound::PipeConfig config;
    config.stretch = ps2::os::env("PS2_AUDIO_STRETCH") != "0";
    config.steer = ps2::os::env("PS2_AUDIO_STEER") != "0";
    static ps2sound::SoundPipe pipe(config);
    g_pipe = &pipe;
    g_audio = audio_start(audio_fill, nullptr);
    if (g_audio) {
        ps2::set_audio_layout(2);
        ps2::set_audio_sink([](const std::int16_t *samples, std::size_t frames) { g_pipe->push(samples, frames, audio_seconds()); });
    }
    mark("sound: %s", g_audio ? "48 kHz stereo" : "no output");
    return true;
}

void poll_input() { poll_pads(); }

void show_message_box(const std::string &, const std::string &) {}  // (the console: the log has it)

int run_window(const std::function<int()> &emulate) {
    // param.json's attribute3 asks the console for 119.88 Hz; the display's mode list says 59.94 (the probe). The presenter
    // measures the real spacing of its presents; this is only where its estimate starts
    if (ps2vk_screen_refresh) ps2vk_screen_refresh(ps2::os::env("PS5_REFRESH").empty() ? 119.88 : std::atof(ps2::os::env("PS5_REFRESH").c_str()));
    mark("graphics: the device");
    ps2::init_graphics();
    mark("graphics: the display's surface");
    ps2::WindowTarget target;
    target.kind = ps2::WindowTarget::Display;
    target.width = 3840, target.height = 2160;  // (the backend takes the display's own mode; these are the fallback)
    if (!ps2::attach_window(target)) {
        mark("graphics: NO SURFACE - the title cannot show anything");
        return 1;
    }
    mark("graphics: presenting to the display");
    ps2::g_options.on_vblank = [] {
        const auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        const auto cpu_ms = [] {
            timespec t{};
            ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
            return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) / 1e6;
        };
        static Clock::time_point last = Clock::now();
        static double last_cpu = cpu_ms();
        const Clock::time_point t0 = Clock::now();
        const double cpu = cpu_ms();
        ps2::post_present();
        const Clock::time_point t1 = Clock::now();
        pace();
        const Clock::time_point t2 = Clock::now();
        ps2::flight::note(ps2::flight::kFrame, ms(last, t2), ms(t0, t1));  // (the frame's wall time, its wait for the present side)
        if (g_frames_on) {
            static std::uint64_t last_shapes = 0, last_interpreted = 0;
            const ps2::rt_stats::Last &drawn = ps2::rt_stats::last();  // (H149: the drawing thread's last picture)
            const std::uint64_t shapes = ps2::primitives_drawn(), interpreted = ps2::vu1_interpreted_calls();
            char line[160];
            const int n = std::snprintf(line, sizeof line, "%llu %.2f %.2f %.2f %.2f %.0f %llu %llu %.2f %u %.2f %.2f %.2f\n", static_cast<unsigned long long>(ps2::frames_run()), ms(last, t2), cpu - last_cpu, ms(t0, t1),
                         ms(t1, t2), g_pipe ? g_pipe->queued_ms() : 0.0, static_cast<unsigned long long>(shapes - last_shapes),
                         static_cast<unsigned long long>(interpreted - last_interpreted), static_cast<double>(drawn.busy.load(std::memory_order_relaxed)),
                         drawn.submits.load(std::memory_order_relaxed), static_cast<double>(drawn.driver.load(std::memory_order_relaxed)),
                         static_cast<double>(drawn.driver_cpu.load(std::memory_order_relaxed)), static_cast<double>(ps2vk_gpu_picture_ms ? ps2vk_gpu_picture_ms() : 0.0f));
            if (n > 0) g_frames_later.add(line, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof line - 1));
            last_shapes = shapes, last_interpreted = interpreted;
        }
        // PS2_FRAME_LOG (a stress title's telemetry: scripts/telemetry.py report reads it): the PC host's frame log, its
        // columns - the game thread's CPU where the PC has every thread's (one clock for all threads on the console)
        if (g_telemetry_frames.fd >= 0) {
            static std::uint64_t shapes_before = 0, interpreted_before = 0;
            const std::uint64_t shapes = ps2::primitives_drawn(), interpreted = ps2::vu1_interpreted_calls();
            char line[160];
            const int n = std::snprintf(line, sizeof line, "%llu %.2f %.2f %.2f %.2f %llu %llu %.0f\n", static_cast<unsigned long long>(ps2::frames_run()), ms(last, t2),
                                        cpu - last_cpu, ms(t0, t1), ms(t1, t2), static_cast<unsigned long long>(shapes - shapes_before),
                                        static_cast<unsigned long long>(interpreted - interpreted_before), g_pipe ? g_pipe->queued_ms() : 0.0);
            shapes_before = shapes, interpreted_before = interpreted;
            if (n > 0) g_telemetry_frames.add(line, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof line - 1));
        }
        last = t2, last_cpu = cpu_ms();
        static std::uint64_t n = 0;
        if (++n == 1 || n == 60 || n % 3600 == 0) mark("frame %llu", static_cast<unsigned long long>(ps2::frames_run()));
    };
    ps2::start_render_thread();
    if (ps2::os::env("PS2_NO_VU_THREAD").empty()) {
        ps2::start_vu_thread();
        std::thread(ps2::run_vu_thread).detach();
    }
    std::atomic<bool> done{false};
    int result = 0;
    mark("the game starts");
    std::thread emulation([&] {
        result = emulate();
        done.store(true);
        ps2::wake_render_thread();
    });
    const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> none;
    const auto no_speed = [] {};
    while (!done.load()) {
        poll_pads();
        if (ps2::render_pending(true, none, no_speed, 8.0) == ps2::Rendered::idle) ps2::wait_render_work(4);
    }
    emulation.join();
    mark("the game ended: %d", result);
    ps2::flush_memory_card();
    audio_stop();
    if (ps2::g_options.on_exit) ps2::g_options.on_exit();
    std::fflush(nullptr);
    flight::write_catches();
    later_stop();
    title_copy_out();
    return result;  // (back through main to the CRT, which asks the shell to close the title: platform.c catchReturnFromMain)
}

// --- what the game port's native code asks the host -----------------------------------------------------------------------
// No keyboard or mouse on the console: the PC's key commands (debug keys, the free camera, photo mode) report "nothing
// pressed"; their states are kept so the port's own logic (it switches them off when a race ends) runs as on the PC.
namespace ps2 {

std::uint32_t debug_keys_take() { return 0; }
std::uint32_t modern_keys_take() { return 0; }
void set_in_race(bool in_race) { g_race.store(in_race, std::memory_order_relaxed); }
bool in_race() { return g_race.load(std::memory_order_relaxed); }
void set_driving(bool) {}  // (the keyboard's race layout: no keyboard on the console)
bool driving() { return false; }
void set_race_menu(bool) {}  // (the keyboard's Enter: no keyboard on the console)
bool race_menu() { return false; }
int input_device() { return 2; }  // (the console: the DualSense)
std::string key_name_for(int, bool) { return {}; }
unsigned input_generation() { return 1; }
bool edit_mode() { return g_edit.load(std::memory_order_relaxed); }
void set_edit_mode(bool on) { g_edit.store(on, std::memory_order_relaxed); }
bool editor_session() { return g_session.load(std::memory_order_relaxed); }
void set_editor_session(bool on) {
    g_session.store(on, std::memory_order_relaxed);
    if (!on) g_edit.store(false, std::memory_order_relaxed);
}
std::uint64_t edit_pad() { return g_edit_pad.load(std::memory_order_relaxed); }
std::uint16_t host_buttons() { return g_host_buttons.load(std::memory_order_relaxed); }
bool host_ps_button() { return false; }  // (the PS button is the system's)
void set_pad_capture(bool on, std::uint16_t) { g_capture.store(on, std::memory_order_relaxed); }
bool photo_key_take() { return false; }
bool free_cam_mode() { return g_free_cam.load(std::memory_order_relaxed); }
void set_free_cam_mode(bool on) { g_free_cam.store(on, std::memory_order_relaxed); }
FreeCamInput free_cam_input() { return {}; }

}  // namespace ps2

// What Rust's standard library names and the console's libc does not have (FreeBSD 11 underneath, std built for 12):
// processes, unix sockets, pipes - nothing our crates call. Each refuses with ENOSYS; the link script binds libc's names
// to these and keeps them local (a title may not export libc's names: PS5_Vulkan's radv-link.sh does the same for its own).
extern "C" {
struct sockaddr;
struct dl_phdr_info;
int nfs_ps5_accept4(int, sockaddr *, unsigned *, int) { errno = ENOSYS; return -1; }
int nfs_ps5_getpeereid(int, uid_t *, gid_t *) { errno = ENOSYS; return -1; }
int nfs_ps5_killpg(int, int) { errno = ENOSYS; return -1; }
int nfs_ps5_mkfifo(const char *, mode_t) { errno = ENOSYS; return -1; }
int nfs_ps5_pipe2(int *, int) { errno = ENOSYS; return -1; }
int nfs_ps5_setgid(gid_t) { errno = ENOSYS; return -1; }
// The same for names only libkernel_sys's stub defines: in a title each import is null and its first call jumps to 0.
// (Rust's std: process and ownership calls nothing of ours makes; libc++'s filesystem: pathconf)
int nfs_ps5_chown(const char *, uid_t, gid_t) { errno = ENOSYS; return -1; }
int nfs_ps5_lchown(const char *, uid_t, gid_t) { errno = ENOSYS; return -1; }
int nfs_ps5_fchown(int, uid_t, gid_t) { errno = ENOSYS; return -1; }
int nfs_ps5_chroot(const char *) { errno = ENOSYS; return -1; }
int nfs_ps5_fork(void) { errno = ENOSYS; return -1; }
int nfs_ps5_linkat(int, const char *, int, const char *, int) { errno = ENOSYS; return -1; }
int nfs_ps5_setpgid(int, int) { errno = ENOSYS; return -1; }
int nfs_ps5_setsid(void) { errno = ENOSYS; return -1; }
// (boot 5, 2026-12-15: std::filesystem::current_path threw "call to pathconf failed" from the menus - libc++ asks the
// longest path before getcwd and takes no refusal) the usual limits
long nfs_ps5_pathconf(const char *, int name) {
    if (name == _PC_PATH_MAX) return 1024;
    if (name == _PC_NAME_MAX) return 255;
    errno = EINVAL;
    return -1;
}
const char *nfs_ps5_gai_strerror(int) { return "name lookup failed"; }
// Rust names every thread it starts: accepted and dropped
int nfs_ps5_pthread_setname_np(void *, const char *) { return 0; }
// (std's backtrace walks the loaded objects with it: none reported - a Rust panic aborts without symbol names)
int nfs_ps5_dl_iterate_phdr(int (*)(dl_phdr_info *, unsigned long, void *), void *) { return 0; }
}

// (the path calls - the run folder and the read-only data root - are host/launch.cpp's now: the PC runs them too)

