// The safe problem report and the Diagnostics choices: host/safe_report.hpp says what and why (BUG_REPORTER_LAUNCHER_PLAN.md).

#include "safe_report.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <atomic>
#include <regex>
#include <sstream>
#include <thread>
#include <vector>

#include "ps2/system.hpp"

#include <zlib.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <unistd.h>
#else
#include <sys/utsname.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

extern "C" bool ps2vk_memory_use(std::uint64_t *used, std::uint64_t *budget);  // (runtime/src/vk/webgpu_vk.cpp)
extern "C" int ps2vk_memory_text(char *out, std::size_t size);  // (H170: what we hold on the card, by kind)

namespace safe_report {
namespace {

constexpr int kKeep = 5;  // reports kept
constexpr std::uintmax_t kMaxText = 8u << 20;  // a text file over this is cut to its last part

std::string read_text(const fs::path &p, std::uintmax_t limit = kMaxText) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::error_code e;
    const std::uintmax_t size = fs::file_size(p, e);
    if (!e && size > limit) f.seekg(static_cast<std::streamoff>(size - limit));
    std::ostringstream s;
    s << f.rdbuf();
    std::string t = s.str();
    if (!e && size > limit) t = "(the first " + std::to_string((size - limit) >> 10) + " KB are cut)\n" + t;
    return t;
}
[[maybe_unused]] std::string read_small(const fs::path &p) {  // (a system file: /proc and /sys give no true size)
    std::ifstream f(p, std::ios::binary);
    std::string t;
    char b[512];
    while (f && t.size() < 4096) {
        f.read(b, sizeof b);
        t.append(b, static_cast<std::size_t>(f.gcount()));
    }
    return t;
}
std::string read_bytes(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}
void write_text(const fs::path &p, const std::string &t) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << t;
}

void set_env(const char *name, const std::string &value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());  // (an empty value removes it)
#else
    if (value.empty()) ::unsetenv(name);
    else ::setenv(name, value.c_str(), 1);
#endif
}
std::string env(const char *name) {
    const char *v = std::getenv(name);
    return v ? v : "";
}

std::string stamp() {
    const std::time_t t = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    char s[32];
    std::strftime(s, sizeof s, "%Y-%m-%d_%H-%M-%S", &local);
    return s;
}

fs::path reports(const fs::path &saves) { return saves / "reports"; }
fs::path current(const fs::path &saves) { return reports(saves) / "current"; }

// ---- what is replaced in every text ----

std::string home_dir() {
#ifdef _WIN32
    std::string h = env("USERPROFILE");
#else
    std::string h = env("HOME");
#endif
    return h;
}
std::string user_name() {
#ifdef _WIN32
    std::string u = env("USERNAME");
#else
    std::string u = env("USER");
    if (u.empty()) u = env("LOGNAME");
#endif
    if (u.empty()) u = fs::path(home_dir()).filename().string();
    return u;
}
std::string computer_name() {
#ifdef _WIN32
    return env("COMPUTERNAME");
#else
    char host[256] = {};
    if (::gethostname(host, sizeof host - 1) != 0) return {};
    std::string h = host;
    if (const auto dot = h.find('.'); dot != std::string::npos) h = h.substr(0, dot);  // (macOS: name.local)
    return h;
#endif
}

void replace_all(std::string &t, const std::string &from, const std::string &to, bool any_case = false) {
    if (from.size() < 3) return;  // (too short to be told apart from ordinary words)
    if (!any_case) {
        for (std::size_t at = 0; (at = t.find(from, at)) != std::string::npos; at += to.size()) t.replace(at, from.size(), to);
        return;
    }
    std::string lower = t, f = from;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::transform(f.begin(), f.end(), f.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::string out;
    std::size_t last = 0;
    for (std::size_t at = 0; (at = lower.find(f, at)) != std::string::npos; at += f.size()) {
        out.append(t, last, at - last);
        out += to;
        last = at + f.size();
    }
    out.append(t, last, std::string::npos);
    t = out;
}

// a folder as it may be written: with / or \, and (Windows) with either case of its drive letter
std::vector<std::string> spellings(const fs::path &p) {
    std::vector<std::string> out;
    std::error_code e;
    fs::path full = fs::weakly_canonical(p, e);
    if (e) full = p;
    for (std::string s : {full.string(), p.string()}) {
        if (s.empty()) continue;
        while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
        std::string a = s, b = s;
        std::replace(a.begin(), a.end(), '\\', '/');
        std::replace(b.begin(), b.end(), '/', '\\');
        for (const std::string &x : {s, a, b})
            if (std::find(out.begin(), out.end(), x) == out.end()) out.push_back(x);
    }
    std::sort(out.begin(), out.end(), [](const std::string &x, const std::string &y) { return x.size() > y.size(); });
    return out;
}

// e-mail, MAC and network addresses taken out of a text, line by line: std::regex is slow (D13: the report of a 32-minute session held the
// closed game on its last picture for minutes), so a line first has to hold what a match cannot do without: an @, five ':' / '-' or three
// '.' with (hex) digits between them. No pattern crosses a line's end.
std::string without_addresses(const std::string &text) {
    static const std::regex ip(R"(\b(?:\d{1,3}\.){3}\d{1,3}\b)"), mac(R"(\b(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b)"),
        mail(R"([A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,})");
    std::string out;
    out.reserve(text.size());
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        end = end == std::string::npos ? text.size() : end + 1;
        bool has_mail = false, has_mac = false, has_ip = false;
        int dots = 0, marks = 0;
        char before = 0;
        for (std::size_t i = at; i < end; ++i) {
            const char ch = text[i];
            const bool digit = ch >= '0' && ch <= '9', hex = digit || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
            const bool digit_before = before >= '0' && before <= '9';
            has_mail |= ch == '@';
            if (digit) has_ip |= dots >= 3;
            else dots = ch == '.' && digit_before ? dots + 1 : 0;
            if (hex) has_mac |= marks >= 5;
            else marks = (ch == ':' || ch == '-') && (digit_before || (before >= 'a' && before <= 'f') || (before >= 'A' && before <= 'F')) ? marks + 1 : 0;
            before = ch;
        }
        if (has_mail || has_mac || has_ip) {
            std::string line = text.substr(at, end - at);
            if (has_mail) line = std::regex_replace(line, mail, "<e-mail>");
            if (has_mac) line = std::regex_replace(line, mac, "<mac>");
            if (has_ip) line = std::regex_replace(line, ip, "<address>");
            out += line;
        } else {
            out.append(text, at, end - at);
        }
        at = end;
    }
    return out;
}

}  // namespace

std::string clean(const std::string &text, const fs::path &saves) {
    std::string t = text;
#ifdef _WIN32
    const bool any_case = true;  // (Windows' paths are the same in any case)
#else
    const bool any_case = false;
#endif
    for (const std::string &s : spellings(saves)) replace_all(t, s, "<Saves>", any_case);
    for (const std::string &s : spellings(saves.parent_path())) replace_all(t, s, "<game>", any_case);
    const std::string home = home_dir();
    if (!home.empty())
        for (const std::string &s : spellings(home)) replace_all(t, s, "<home>", any_case);
    // the account and computer names anywhere else (a path that is not under the home folder, a window title, a device name)
    replace_all(t, user_name(), "<user>", true);
    replace_all(t, computer_name(), "<computer>", true);
    return without_addresses(t);
}

namespace {

// ---- system information ----

std::string first_match(const std::string &text, const char *key) {
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);)
        if (line.rfind(key, 0) == 0) {
            const auto colon = line.find_first_of(":=");
            std::string v = colon == std::string::npos ? line : line.substr(colon + 1);
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '"')) v.erase(v.begin());
            while (!v.empty() && (v.back() == ' ' || v.back() == '"' || v.back() == '\r')) v.pop_back();
            return v;
        }
    return {};
}

std::string system_text(const std::string &log) {
    std::string s = "System\n\n";
#if defined(_WIN32)
    HKEY key;
    char cpu[256] = "?";
    DWORD size = sizeof cpu;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        RegQueryValueExA(key, "ProcessorNameString", nullptr, nullptr, reinterpret_cast<BYTE *>(cpu), &size);
        RegCloseKey(key);
    }
    s += std::string("CPU:        ") + cpu + "\n";
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    s += "CPU threads: " + std::to_string(si.dwNumberOfProcessors) + "\n";
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (GlobalMemoryStatusEx(&m)) s += "RAM:        " + std::to_string((m.ullTotalPhys + (1ull << 29)) >> 30) + " GB\n";
    using RtlGetVersion = LONG(WINAPI *)(OSVERSIONINFOW *);
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    if (auto f = reinterpret_cast<RtlGetVersion>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion")); f && f(&v) == 0)
        s += "OS:         Windows " + std::string(v.dwBuildNumber >= 22000 ? "11" : "10") + " (build " + std::to_string(v.dwBuildNumber) + ")\n";
#elif defined(__APPLE__)
    auto sys = [](const char *name) {
        char b[256] = {};
        size_t n = sizeof b - 1;
        return sysctlbyname(name, b, &n, nullptr, 0) == 0 ? std::string(b) : std::string("?");
    };
    std::uint64_t mem = 0;
    size_t n = sizeof mem;
    sysctlbyname("hw.memsize", &mem, &n, nullptr, 0);
    int threads = 0;
    n = sizeof threads;
    sysctlbyname("hw.logicalcpu", &threads, &n, nullptr, 0);
    s += "CPU:        " + sys("machdep.cpu.brand_string") + "\nCPU threads: " + std::to_string(threads) + "\nRAM:        " +
         std::to_string((mem + (1ull << 29)) >> 30) + " GB\nMac:        " + sys("hw.model") + "\nOS:         macOS " + sys("kern.osproductversion") + "\n";
#else
    std::string cpuinfo, meminfo;
    { std::ifstream f("/proc/cpuinfo"); std::ostringstream o; o << f.rdbuf(); cpuinfo = o.str(); }
    { std::ifstream f("/proc/meminfo"); std::ostringstream o; o << f.rdbuf(); meminfo = o.str(); }
    const std::string os = read_small("/etc/os-release");
    std::string threads = std::to_string(std::count(cpuinfo.begin(), cpuinfo.end(), '\n') ? static_cast<long>(sysconf(_SC_NPROCESSORS_ONLN)) : 0);
    s += "CPU:        " + first_match(cpuinfo, "model name") + "\nCPU threads: " + threads + "\n";
    const std::string kb = first_match(meminfo, "MemTotal");
    s += "RAM:        " + std::to_string((std::strtoull(kb.c_str(), nullptr, 10) + (1u << 19)) >> 20) + " GB\n";
    utsname u{};
    uname(&u);
    s += "OS:         " + first_match(os, "PRETTY_NAME") + " (kernel " + u.release + ")\n";
    // (a Steam Deck says so here: "Jupiter" / "Galileo")
    std::string product = read_small("/sys/class/dmi/id/product_name"), vendor = read_small("/sys/class/dmi/id/sys_vendor");
    while (!product.empty() && (product.back() == '\n' || product.back() == ' ')) product.pop_back();
    while (!vendor.empty() && (vendor.back() == '\n' || vendor.back() == ' ')) vendor.pop_back();
    if (!product.empty()) s += "Machine:    " + vendor + " " + product + "\n";
    s += "Desktop:    " + env("XDG_CURRENT_DESKTOP") + " (" + env("XDG_SESSION_TYPE") + ")\n";
#endif
    // the graphics card, its driver and the screens: as the run's own log names them
    s += "\nGraphics and screens (from the game's log):\n";
    std::istringstream in(log);
    int n_lines = 0;
    for (std::string line; std::getline(in, line) && n_lines < 60;) {
        const bool vk = line.rfind("[vk]", 0) == 0 && (line.find("Vulkan ") != std::string::npos || line.find("device") != std::string::npos ||
                                                       line.find("driver") != std::string::npos || line.find("memory") != std::string::npos);
        const bool screen = line.rfind("[window]", 0) == 0 && (line.find("screen") != std::string::npos || line.find("display") != std::string::npos ||
                                                               line.find("refresh") != std::string::npos || line.find("video driver") != std::string::npos);
        const bool audio = line.rfind("[audio] sound device", 0) == 0;
        const bool card = line.rfind("[vk-info]", 0) == 0 && line.find("extensions (") == std::string::npos;  // (the long list: log.txt)
        if (vk || screen || audio || card) s += "    " + line + "\n", ++n_lines;
    }
    if (!n_lines) s += "    (none in the log)\n";
    return s;
}

// ---- the zip (deflated with zlib; no ZIP64: every part is far under 4 GB) ----

struct Zip {
    std::string out, central;
    std::uint16_t count = 0;
    static void u16(std::string &b, std::uint16_t v) { b += static_cast<char>(v & 0xFF), b += static_cast<char>(v >> 8); }
    static void u32(std::string &b, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) b += static_cast<char>((v >> (8 * i)) & 0xFF);
    }
    void add(const std::string &name, const std::string &data) {
        std::string packed;
        packed.resize(compressBound(static_cast<uLong>(data.size())) + 64);
        z_stream z{};
        deflateInit2(&z, Z_BEST_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
        z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.data()));
        z.avail_in = static_cast<uInt>(data.size());
        z.next_out = reinterpret_cast<Bytef *>(packed.data());
        z.avail_out = static_cast<uInt>(packed.size());
        deflate(&z, Z_FINISH);
        packed.resize(z.total_out);
        deflateEnd(&z);
        const std::uint32_t crc = static_cast<std::uint32_t>(crc32(0, reinterpret_cast<const Bytef *>(data.data()), static_cast<uInt>(data.size())));
        const std::uint32_t at = static_cast<std::uint32_t>(out.size());
        // local header
        u32(out, 0x04034b50), u16(out, 20), u16(out, 0x0800), u16(out, 8), u16(out, 0), u16(out, 0x21);  // (UTF-8 names; 1980-01-01)
        u32(out, crc), u32(out, static_cast<std::uint32_t>(packed.size())), u32(out, static_cast<std::uint32_t>(data.size()));
        u16(out, static_cast<std::uint16_t>(name.size())), u16(out, 0);
        out += name, out += packed;
        // its central directory entry
        u32(central, 0x02014b50), u16(central, 20), u16(central, 20), u16(central, 0x0800), u16(central, 8), u16(central, 0), u16(central, 0x21);
        u32(central, crc), u32(central, static_cast<std::uint32_t>(packed.size())), u32(central, static_cast<std::uint32_t>(data.size()));
        u16(central, static_cast<std::uint16_t>(name.size())), u16(central, 0), u16(central, 0), u16(central, 0), u16(central, 0);
        u32(central, 0), u32(central, at);
        central += name;
        ++count;
    }
    std::string finish() {
        const std::uint32_t at = static_cast<std::uint32_t>(out.size());
        std::string all = out + central;
        u32(all, 0x06054b50), u16(all, 0), u16(all, 0), u16(all, count), u16(all, count);
        u32(all, static_cast<std::uint32_t>(central.size())), u32(all, at), u16(all, 0);
        return all;
    }
};

fs::path newest(const fs::path &folder, const std::string &prefix, const std::string &suffix) {
    fs::path best;
    fs::file_time_type when{};
    std::error_code e;
    for (fs::directory_iterator it(folder, e), end; !e && it != end; it.increment(e)) {
        const std::string n = it->path().filename().string();
        if (n.rfind(prefix, 0) != 0 || n.size() < suffix.size() || n.compare(n.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        std::error_code te;
        const auto t = fs::last_write_time(it->path(), te);
        if (best.empty() || t > when) best = it->path(), when = t;
    }
    return best;
}

void prune(const fs::path &saves) {
    std::vector<std::pair<fs::file_time_type, fs::path>> found;
    std::error_code e;
    for (fs::directory_iterator it(reports(saves), e), end; !e && it != end; it.increment(e)) {
        const std::string n = it->path().filename().string();
        if (n.rfind("report_", 0) == 0 && it->path().extension() == ".zip") {
            std::error_code te;
            found.emplace_back(fs::last_write_time(it->path(), te), it->path());
        }
    }
    std::sort(found.begin(), found.end());
    for (std::size_t i = 0; i + kKeep < found.size(); ++i) fs::remove(found[i].second, e);
}

}  // namespace

// ---- the choices ----

Choices load(const fs::path &saves) {
    Choices c;
    const std::string t = read_text(saves / "diagnostics.ini", 1 << 16);
    auto get = [&](const char *key, bool &v) {
        const std::string s = first_match(t, key);
        if (!s.empty()) v = s[0] == '1';
    };
    get("diagnostics", c.diagnostics), get("flight", c.flight), get("frames", c.frames), get("late", c.late), get("hitches", c.hitches);
    get("present", c.present), get("shown", c.shown), get("stutter", c.stutter), get("pictures", c.pictures);
    return c;
}

void save(const fs::path &saves, const Choices &c) {
    std::error_code e;
    fs::create_directories(saves, e);
    auto b = [](bool v) { return v ? "1" : "0"; };
    write_text(saves / "diagnostics.ini",
               std::string("# The start window's Diagnostics choices (1 on, 0 off)\n") + "diagnostics=" + b(c.diagnostics) + "\nflight=" + b(c.flight) +
                   "\nframes=" + b(c.frames) + "\nlate=" + b(c.late) + "\nhitches=" + b(c.hitches) + "\npresent=" + b(c.present) + "\nshown=" +
                   b(c.shown) + "\nstutter=" + b(c.stutter) + "\npictures=" + b(c.pictures) + "\n");
}

void apply(const fs::path &saves, const Choices &c) {
    const bool d = c.diagnostics;
    const fs::path cur = current(saves);
    // (the diagnostics' files of a run before are in its report already; cleared here, before the program that opens them starts)
    std::error_code e;
    fs::create_directories(cur, e);
    for (const fs::path &folder : {cur, cur / "pictures"})
        for (fs::directory_iterator it(folder, e), end; !e && it != end; it.increment(e)) {
            std::error_code re;
            if (it->is_regular_file(re)) fs::remove(it->path(), re);
        }
    e.clear();
    set_env("NFS_DIAGNOSTICS", d ? "1" : "");
    set_env("PS2_FLIGHT", d && c.flight ? "30" : "");
    set_env("PS2_FRAME_LOG", d && c.frames ? (cur / "frames.txt").string() : "");
    set_env("PS2_LATE_LOG", d && c.late ? "25" : "");
    set_env("PS2_HITCH_LOG", d && c.hitches ? "50" : "");
    set_env("PS2_PRESENT_LOG", d && c.present ? "1" : "");
    set_env("PS2_SHOWN_LOG", d && c.shown ? (cur / "shown.txt").string() : "");
    set_env("PS2_STUTTER_LOG", d && c.stutter ? "1" : "");
    set_env("PS2_VK_PICTURES_LOG", d && c.pictures ? (cur / "pictures.txt").string() : "");
}

bool on() { return env("NFS_DIAGNOSTICS") == "1"; }

// ---- while the run goes (Diagnostics on; the lead 2026-12-26: issue 2's 8 GB machine, the patchy reflections no card here shows) ----

namespace {

constexpr int kMemoryEvery = 10;   // s: a memory line
constexpr int kPictureEvery = 30;  // s: a picture
constexpr int kPicturesKept = 6;   // the newest kept (the last three minutes)

// this process's memory in use and the computer's memory still free, in bytes
void process_memory(std::uint64_t &used, std::uint64_t &free_ram) {
    used = free_ram = 0;
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof pm;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pm), sizeof pm)) used = pm.PrivateUsage;
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (GlobalMemoryStatusEx(&m)) free_ram = m.ullAvailPhys;
#elif defined(__APPLE__)
    task_vm_info_data_t vm{};
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm), &n) == KERN_SUCCESS) used = vm.phys_footprint;
    vm_statistics64_data_t st{};
    n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&st), &n) == KERN_SUCCESS)
        free_ram = (static_cast<std::uint64_t>(st.free_count) + st.inactive_count) * static_cast<std::uint64_t>(vm_page_size);
#else
    const long page = sysconf(_SC_PAGESIZE);
    unsigned long long size = 0, resident = 0;
    if (std::FILE *f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%llu %llu", &size, &resident) == 2) used = resident * static_cast<std::uint64_t>(page);
        std::fclose(f);
    }
    std::istringstream in(read_text("/proc/meminfo", 1 << 16));
    for (std::string line; std::getline(in, line);)
        if (line.rfind("MemAvailable:", 0) == 0) free_ram = std::strtoull(line.c_str() + 13, nullptr, 10) * 1024ull;
#endif
}

std::atomic<bool> g_watching{false};

void watch(fs::path cur) {
    const fs::path pictures = cur / "pictures";
    std::error_code e;
    fs::create_directories(pictures, e);
    std::ofstream mem(cur / "memory.txt");
    mem << "seconds  game MB  free RAM MB  graphics MB / budget MB  | held by kind (count)\n" << std::flush;
    const auto start = std::chrono::steady_clock::now();
    for (int s = 1; g_watching.load(); ++s) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!g_watching.load()) break;
        if (s % kMemoryEvery == 0 && mem) {
            char line[512], kinds[256] = "";
            std::uint64_t used, free_ram, gpu_used, gpu_budget;
            ps2vk_memory_text(kinds, sizeof kinds);  // (H170, GPU_SUPPORT_PLAN.md phase 0: render targets, textures, buffers, ray structures)
            process_memory(used, free_ram);
            const bool gpu = ps2vk_memory_use(&gpu_used, &gpu_budget);
            const long secs = static_cast<long>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count());
            if (gpu) std::snprintf(line, sizeof line, "%7ld  %7.0f  %11.0f  %6.0f / %.0f  | %s\n", secs, used / 1048576.0, free_ram / 1048576.0, gpu_used / 1048576.0, gpu_budget / 1048576.0, kinds);
            else std::snprintf(line, sizeof line, "%7ld  %7.0f  %11.0f  (not told)  | %s\n", secs, used / 1048576.0, free_ram / 1048576.0, kinds);
            mem << line << std::flush;
        }
        if (s % kPictureEvery == 0) {
            char name[32];
            std::snprintf(name, sizeof name, "picture_%05d.png", s);
            ps2::screenshot_as((pictures / name).string(), true);  // (quiet: no note on the screen)
            std::vector<fs::path> all;
            for (fs::directory_iterator it(pictures, e), end; !e && it != end; it.increment(e)) all.push_back(it->path());
            std::sort(all.begin(), all.end());
            for (std::size_t i = 0; i + kPicturesKept < all.size(); ++i) fs::remove(all[i], e);
        }
    }
}

}  // namespace

// ---- the run's marker ----

void started(const fs::path &saves, const fs::path &log_file) {
    std::error_code e;
    fs::create_directories(current(saves), e);
    write_text(reports(saves) / ".running", log_file.string() + "\n" + std::to_string(std::time(nullptr)) + "\n");
    if (on() && !g_watching.exchange(true)) std::thread(watch, current(saves)).detach();
}

bool crashed_before(const fs::path &saves, fs::path *log_file) {
    const std::string t = read_text(reports(saves) / ".running", 4096);
    if (t.empty()) return false;
    if (log_file) *log_file = fs::path(t.substr(0, t.find('\n')));
    return true;
}

void forget_crash(const fs::path &saves) {
    std::error_code e;
    fs::remove(reports(saves) / ".running", e);
}

// ---- the report ----

std::string make(const fs::path &saves, const fs::path &log_file, const std::string &reason) {
    std::error_code e;
    fs::create_directories(reports(saves), e);
    const std::string log = read_text(log_file);
    Zip zip;
    std::string listing;
    auto add_text = [&](const std::string &name, const std::string &text, const std::string &what) {
        zip.add(name, clean(text, saves));
        listing += "    " + name + std::string(name.size() < 26 ? 26 - name.size() : 1, ' ') + what + "\n";
    };
    add_text("system.txt", system_text(log), "the computer: CPU, RAM, operating system, graphics card and driver, screens");
    std::string settings;
    for (const char *f : {"settings.ini", "diagnostics.ini", "keys.ini"}) {
        const std::string t = read_text(saves / f, 1 << 18);
        if (!t.empty()) settings += "==== " + std::string(f) + "\n" + t + "\n";
    }
    add_text("settings.txt", settings.empty() ? "(no settings files)\n" : settings, "the game's settings, the diagnostics chosen, the keys");
    add_text("log.txt", log.empty() ? "(the run's log was not found)\n" : log,
             reason == "crash" ? "the run's log, ending with what it said when it crashed" : "the run's log");
    // the run's controller recording from power-on, and the memory card it started from (they replay the run up to its end)
    const fs::path states = saves / "states";
    if (const fs::path rec = newest(states, "run_", ".inputs"); !rec.empty()) {
        add_text("recording.inputs", read_text(rec), "every controller press from start-up (it replays the run)");
        for (const fs::path &card : {fs::path(rec.string() + ".ps2"), fs::path(rec).replace_extension(".ps2")})
            if (fs::exists(card, e)) {
                zip.add("recording.inputs.ps2", read_bytes(card));
                listing += "    recording.inputs.ps2      the memory card as the run started (game saves only)\n";
                break;
            }
    }
    // the diagnostics' own files, and the flight recorder's (the game folder's states/, newer than the run's start)
    for (fs::directory_iterator it(current(saves), e), end; !e && it != end; it.increment(e))
        if (it->is_regular_file()) add_text("diagnostics/" + it->path().filename().string(), read_text(it->path()), "a diagnostics log");
    {  // the game's own pictures (the newest few: no text, nothing to clean)
        std::vector<fs::path> pics;
        for (fs::directory_iterator it(current(saves) / "pictures", e), end; !e && it != end; it.increment(e)) pics.push_back(it->path());
        e.clear();
        std::sort(pics.begin(), pics.end());
        for (const fs::path &pic : pics) zip.add("pictures/" + pic.filename().string(), read_bytes(pic));
        if (!pics.empty()) listing += "    pictures/                 the game's picture every 30 seconds (the last " + std::to_string(pics.size()) + ")\n";
    }
    std::time_t since = 0;
    if (const std::string marker = read_text(reports(saves) / ".running", 4096); !marker.empty())
        since = static_cast<std::time_t>(std::strtoll(marker.substr(marker.find('\n') + 1).c_str(), nullptr, 10));
    std::vector<fs::path> seen;  // (the game folder is often the working folder too: each folder once)
    for (const fs::path &folder : {saves.parent_path() / "states", fs::current_path(e) / "states"}) {
        std::error_code fe;
        const fs::path real = fs::weakly_canonical(folder, fe);
        if (std::find(seen.begin(), seen.end(), real) != seen.end()) continue;
        seen.push_back(real);
        for (fs::directory_iterator it(folder, fe), end; !fe && it != end; it.increment(fe)) {
            const std::string n = it->path().filename().string();
            if (n.rfind("flight_", 0) != 0) continue;
            std::error_code te;
            const auto t = fs::last_write_time(it->path(), te);
            const auto age = std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now() - t).count();
            if (since && std::time(nullptr) - age < since) continue;
            add_text("flight/" + n, read_text(it->path()), "a flight recorder file");
        }
    }
    const std::string about =
        "NFSHP2 Supercomp problem report (" + reason + ", " + stamp() + ")\n\n"
        "Made by the game with Diagnostics ticked in its start window. Attach this zip to an issue on the project's GitHub page.\n\n"
        "What is in it:\n" + listing +
        "\nNothing personal: every folder path, the account name, the computer's name and network addresses are replaced\n"
        "(<home>, <game>, <Saves>, <user>, <computer>, <address>). No other files of the computer are read.\n";
    zip.add("about.txt", about);
    const fs::path out = reports(saves) / ("report_" + stamp() + (reason == "close" ? "" : "_" + reason) + ".zip");
    write_text(out, zip.finish());
    prune(saves);
    std::fprintf(stderr, "[report] problem report (%s): %s\n", reason.c_str(), clean(out.string(), saves).c_str());
    return out.string();
}

void finish(const fs::path &saves, const fs::path &log_file) {
    g_watching = false;
    if (on()) make(saves, log_file, "close");
    forget_crash(saves);
}

}  // namespace safe_report
