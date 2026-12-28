#include "ps2/disc.hpp"
#include "ps2/fit_log.hpp"
#include "ps2/hitch.hpp"
#include "ps2/system.hpp"
#include "ps2/os.hpp"
#include "load_stats.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <filesystem>
#include <vector>
#include <thread>
#include <atomic>
#include <cstdlib>
#include <chrono>

namespace ps2::disc {

namespace {

std::FILE *g_file = nullptr;
Reader g_reader;
Probe g_probe;
std::uint64_t g_size = 0;
std::uint32_t g_layer1 = 0;
std::map<std::string, Entry> g_index;
bool g_indexed = false;  // the reads while the file system is being read are not the game's
struct Extra {  // add_file: a host file at sectors past the image
    std::string path;
    std::uint32_t first, count;
    std::vector<std::uint8_t> data;
};
std::vector<Extra> g_extra;

std::uint32_t u32(const std::uint8_t *p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

std::string upper(std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

void walk(std::uint32_t base, std::uint32_t lba, std::uint32_t size, const std::string &prefix, int depth) {
    if (depth > 16) return;
    std::vector<std::uint8_t> data((size + kSector - 1) / kSector * kSector);
    if (!read(base + lba, static_cast<std::uint32_t>(data.size() / kSector), data.data())) return;
    std::size_t off = 0;
    while (off < size) {
        const std::uint8_t length = data[off];
        if (!length) {
            off = (off / kSector + 1) * kSector;
            continue;
        }
        const std::uint8_t *rec = &data[off];
        off += length;
        const std::uint8_t name_len = rec[32];
        std::string name(reinterpret_cast<const char *>(rec + 33), name_len);
        if (name_len == 1 && (name[0] == 0 || name[0] == 1)) continue;
        const auto semi = name.find(';');
        if (semi != std::string::npos) name = name.substr(0, semi);
        const std::string path = prefix + upper(name);
        const bool dir = rec[25] & 2;
        const Entry entry{base + u32(rec + 2), u32(rec + 10), dir};
        g_index[path] = entry;
        if (dir) walk(base, u32(rec + 2), u32(rec + 10), path + "/", depth + 1);
    }
}

void index_layer(std::uint32_t pvd_sector, std::uint32_t base) {
    std::uint8_t pvd[kSector];
    if (!read(pvd_sector, 1, pvd) || std::memcmp(pvd, "\x01" "CD001", 6) != 0) return;
    walk(base, u32(pvd + 158), u32(pvd + 166), "", 0);
}

void self_check();

}

// The game reads the disc on its own thread as it plays (track sections stream in while driving), and a read that has
// to wait for the drive holds the game up: on a USB disk tens of milliseconds, a visible hitch. So the image is read
// through once in the background when it is opened, which leaves it in the system's file cache, and the game's reads
// are then served from memory (the cache gives the memory back when something else needs it). PS2_DISC_PREFETCH=0
// turns this off.
void prefetch(const std::string &path) {
#if !defined(__EMSCRIPTEN__)
    if (os::env("PS2_DISC_PREFETCH") == "0" || os::env("PS2_DISC_MEMORY") == "1") return;  // (in our memory: hold() reads it)
    std::thread([path] {
        std::FILE *f = os::open(path, "rb");
        if (!f) return;
        const auto start = std::chrono::steady_clock::now();
        std::vector<std::uint8_t> chunk(8u << 20);
        std::uint64_t total = 0;
        for (std::size_t got; (got = std::fread(chunk.data(), 1, chunk.size(), f)) > 0;) total += got;
        std::fclose(f);
        std::fprintf(stderr, "[disc] the image is in the file cache (%.0f MB read in %.1f s): reads come from memory\n", total / 1048576.0,
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    }).detach();
#else
    (void)path;
#endif
}

// PS2_DISC_MEMORY=1 (the console: nothing there keeps the image in a file cache, so the game's reads went to the USB drive
// and held the game thread up to 0.9 s a read - the jukebox's music, the menus' movies, CARS\TEXTURES.BIN; boots 7, 8): the
// whole image in memory of OURS, in 64 MB pieces from malloc (the console's malloc is direct memory, ~11 GB; one mmap of
// 3 GB is its 1 GB of flexible memory and failed, boot 8), filled from its start on a thread; a read inside the filled
// part is a copy, one beyond it reads the file as before. A piece that cannot be had ends the filling there.
constexpr std::uint64_t kPiece = 64ull << 20;
std::vector<std::uint8_t *> g_held;
std::atomic<std::uint64_t> g_held_to{0};
void hold(const std::string &path, std::uint64_t size) {
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    if (os::env("PS2_DISC_MEMORY") != "1" || !size) return;
    g_held.assign(static_cast<std::size_t>((size + kPiece - 1) / kPiece), nullptr);
    std::thread([path, size] {
        std::FILE *f = os::open(path, "rb");
        if (!f) return;
        const auto start = std::chrono::steady_clock::now();
        std::uint64_t total = 0;
        for (std::size_t piece = 0; piece < g_held.size() && total == piece * kPiece; ++piece) {
            const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(kPiece, size - total));
            std::uint8_t *at = static_cast<std::uint8_t *>(std::malloc(want));
            if (!at) {
                std::fprintf(stderr, "[disc] PS2_DISC_MEMORY: no memory for the image's piece %zu (%.0f MB held): the rest is read from the file\n", piece, total / 1048576.0);
                break;
            }
            g_held[piece] = at;
            std::size_t in = 0;
            for (std::size_t got; in < want && (got = std::fread(at + in, 1, std::min<std::size_t>(8u << 20, want - in), f)) > 0;) in += got;
            if (in < want) break;
            total += in;
            g_held_to.store(total, std::memory_order_release);
        }
        std::fclose(f);
        std::fprintf(stderr, "[disc] the image is in our memory (%.0f of %.0f MB in %.1f s): reads of that part are copies\n", total / 1048576.0, size / 1048576.0,
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    }).detach();
#else
    (void)path, (void)size;
#endif
}

std::string g_image_path;  // (the disc-error message: where the player's image is)

bool open(const std::string &path) {
    g_image_path = path;
    g_file = os::open(path, "rb");
    if (!g_file) return false;
    prefetch(path);
#if defined(_WIN32)
    _fseeki64(g_file, 0, SEEK_END);
    const std::uint64_t size = static_cast<std::uint64_t>(_ftelli64(g_file));
#else
    fseeko(g_file, 0, SEEK_END);
    const std::uint64_t size = static_cast<std::uint64_t>(ftello(g_file));
#endif
    hold(path, size);
    std::FILE *file = g_file;
    // PS2_DISC_LOG=1: every read of the image - its sector, sectors, bytes got and the time it took (the console: which
    // files the game reads and what a read from the USB drive costs; scripts/zzdata.py names the sectors)
    const bool log = os::env("PS2_DISC_LOG") == "1";
    return open(path, size, [file, log](std::uint64_t offset, void *out, std::size_t bytes) {
        const auto start = std::chrono::steady_clock::now();
        std::size_t got;
        const bool held = offset + bytes <= g_held_to.load(std::memory_order_acquire);
        if (held) {
            for (std::size_t done = 0; done < bytes;) {
                const std::uint64_t at = offset + done;
                const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(bytes - done, kPiece - at % kPiece));
                std::memcpy(static_cast<std::uint8_t *>(out) + done, g_held[static_cast<std::size_t>(at / kPiece)] + at % kPiece, n);
                done += n;
            }
            got = bytes;
        } else {
#if defined(_WIN32)
            _fseeki64(file, static_cast<long long>(offset), SEEK_SET);
#else
            fseeko(file, static_cast<off_t>(offset), SEEK_SET);
#endif
            got = std::fread(out, 1, bytes, file);
        }
        if (log)
            std::fprintf(stderr, "[disc] read %llu +%llu got %llu in %.1f ms (%s)\n", static_cast<unsigned long long>(offset / kSector),
                         static_cast<unsigned long long>((bytes + kSector - 1) / kSector), static_cast<unsigned long long>(got),
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), held ? "memory" : "file");
        return got;
    });
}

bool open(const std::string &name, std::uint64_t size, Reader reader, Probe probe) {
    g_reader = std::move(reader);
    g_probe = std::move(probe);
    g_size = size;
    g_index.clear();
    g_indexed = false;
    index_layer(16, 0);
    std::uint8_t pvd[kSector];
    read(16, 1, pvd);
    const std::uint32_t layer0 = u32(pvd + 80);
    for (std::uint32_t s = layer0; s < layer0 + 64 && static_cast<std::uint64_t>(s) * kSector < g_size; ++s) {
        std::uint8_t probe[kSector];
        if (read(s, 1, probe) && std::memcmp(probe, "\x01" "CD001", 6) == 0) {
            g_layer1 = s - 16;
            index_layer(s, g_layer1);
            break;
        }
    }
    std::fprintf(stderr, "[disc] %s: %zu files, %llu sectors, layer 1 at %u\n", name.c_str(), g_index.size(),
                 static_cast<unsigned long long>(g_size / kSector), g_layer1);
    g_indexed = true;
    if (!os::env("PS2_DISC_CHECK").empty()) self_check();
    return true;
}

bool is_open() { return static_cast<bool>(g_reader); }

namespace {

// The file a sector belongs to, for a message ("" when none: the directories, the gaps).
std::string file_at(std::uint32_t sector) {
    for (const auto &[path, entry] : g_index)
        if (!entry.directory && sector >= entry.sector && sector - entry.sector <= (entry.size ? (entry.size - 1) / kSector : 0)) return path;
    return {};
}

// One read of the image, with what a failed one gets (H171; before: zeros went to the game, which hung in its loader and wrote log
// lines without end - 17 GB in 8 minutes): tried again up to 3 times, 50 ms apart; still failing, the player is told which file and
// sector and the run ends (ps2::fatal). A read past the image's end is not a failure (the caller logs it short, as before).
// PS2_FAULT_DISC_READ=<frame>[:<count>] (H169, the toolkit's fault injection): from that frame on the next <count> (1) tries fail as
// a bad sector does - 1 shows the retry, 4 and up the message. A test switch.
std::size_t read_checked(std::uint32_t sector, std::uint32_t count, void *out, std::size_t want) {
    const std::uint64_t offset = static_cast<std::uint64_t>(sector) * kSector;
    const std::size_t expect = offset >= g_size ? 0 : static_cast<std::size_t>(std::min<std::uint64_t>(want, g_size - offset));
    static std::atomic<std::uint32_t> failed{0};
    std::size_t got = 0;
    for (int attempt = 0;; ++attempt) {
        static const char *v = std::getenv("PS2_FAULT_DISC_READ");
        static const long long at = v && *v ? std::atoll(v) : -1;
        static std::atomic<long long> left{v && std::strchr(v, ':') ? std::atoll(std::strchr(v, ':') + 1) : 1};
        if (at >= 0 && g_indexed && frame_count() >= static_cast<std::uint64_t>(at) && left.fetch_sub(1) > 0) {
            std::fprintf(stderr, "[fault] PS2_FAULT_DISC_READ: the read of sector %u count %u at frame %llu fails (a test)\n", sector, count, static_cast<unsigned long long>(frame_count()));
            got = 0;
        } else {
            got = g_reader(offset, out, want);
        }
        if (got >= expect || !g_indexed || (g_probe && !g_probe(offset, want))) return got;  // (not there yet - a download - is not a failure)
        const std::uint32_t n = ++failed;
        if (n <= 5 || n % 100 == 0)  // (a failing drive: not a line per read)
            std::fprintf(stderr, "[disc] READ FAILED: sector %u count %u, %zu of %zu bytes, try %d of 4 (failed reads so far: %u)\n", sector, count, got, expect, attempt + 1, n);
        if (attempt == 3) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const std::string file = file_at(sector);
    // (the lead, 2026-12-28: no "copying your own disc"; say it may be corrupted and where to put another image)
    std::error_code full_error;
    std::filesystem::path image = std::filesystem::absolute(std::filesystem::path(g_image_path), full_error);
    if (full_error) image = g_image_path;
    fatal("Sorry, the game could not read its disc image and has to close.\n\n"
          "The disc image may be corrupted. Please try another disc image: put it in this folder in place of the old one, with the same name:\n" +
          (image.has_parent_path() ? image.parent_path().string() : std::string(".")) + "\n" + (image.has_filename() ? image.filename().string() : std::string()) +
          "\n\n(For a problem report: " + (file.empty() ? std::string() : "file " + file + ", ") + "sector " + std::to_string(sector) + ", " +
          std::to_string(count) + " sectors, tried 4 times.)");
}

}

bool read(std::uint32_t sector, std::uint32_t count, void *out) {
    for (const Extra &e : g_extra)
        if (sector >= e.first && sector < e.first + e.count) {
            const std::size_t at = static_cast<std::size_t>(sector - e.first) * kSector, want = static_cast<std::size_t>(count) * kSector;
            const std::size_t got = at < e.data.size() ? std::min(want, e.data.size() - at) : 0;
            if (got) std::memcpy(out, e.data.data() + at, got);
            if (got < want) std::memset(static_cast<std::uint8_t *>(out) + got, 0, want - got);
            return true;
        }
    if (!g_reader) return false;
    const cost::Timer time_it(cost::kDisc);
    const std::size_t want = static_cast<std::size_t>(count) * kSector;
    if (cost::g_on) cost::g_disc_bytes += want;
    const auto started = hitch::on() ? hitch::Clock::now() : hitch::Clock::time_point{};
    std::size_t got = read_checked(sector, count, out, want);
    if (hitch::on()) {  // PS2_HITCH_LOG=<ms>: a disc read that held the game up (one third of the limit, since a frame has other work too)
        const double ms = hitch::ms_since(started);
        if (ms > hitch::threshold_ms() / 3) std::fprintf(stderr, "[hitch] disc read of %u sectors at sector %u (%.1f MB) took %.1f ms\n", count, sector, want / 1048576.0, ms);
    }
    if (got < want) std::memset(static_cast<std::uint8_t *>(out) + got, 0, want - got);
    if (fit::on()) fit::disc_read(frames_run(), now(), sector, count, out, want);  // (PS2_FIT_DIR)
    // A game on a two-layer disc reads the second layer with the same sector numbers, which simply continue: the layer
    // boundary is not a gap in the image. Say so once, and say it when a read comes back short (the rest is filled with
    // zeros, which would otherwise go unnoticed). PS2_TRACE_DISC=1 prints every read in layer 1 and past the 4 GiB line.
    static const bool trace = !os::env("PS2_TRACE_DISC").empty();
    static std::uint32_t short_reads = 0, layer1_reads = 0;
    if (g_indexed && g_layer1 && count && sector + count > g_layer1 && (!layer1_reads++ || trace))
        std::fprintf(stderr, "[disc] read in layer 1: sector %u count %u (read %u)\n", sector, count, layer1_reads);
    if (got < want && count && short_reads++ < 20)
        std::fprintf(stderr, "[disc] short read: sector %u count %u, %zu of %zu bytes (the rest is zero)\n", sector, count, got, want);
    return got > 0 || !count;
}

namespace {

// FNV-1a of one sector, to compare with the same sector read by another program (scripts/disc.py reads the image with
// plain Python). The 4 GiB line lies in the second layer of a two-layer disc, and a read there is the one a 32-bit offset
// would get wrong.
std::uint64_t checksum(std::uint32_t sector) {
    std::uint8_t data[kSector];
    read(sector, 1, data);
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (const std::uint8_t b : data) h = (h ^ b) * 0x100000001B3ull;
    return h;
}

void self_check() {
    const std::uint32_t last = static_cast<std::uint32_t>(g_size / kSector ? g_size / kSector - 1 : 0);
    for (const std::uint32_t s : {0u, 16u, g_layer1, g_layer1 + 16u, (1u << 21) - 1u, 1u << 21, (1u << 21) + 1u, last})
        if (s <= last) std::fprintf(stderr, "[disc-check] sector %u fnv1a %016llx\n", s, static_cast<unsigned long long>(checksum(s)));
    for (const auto &[path, entry] : g_index)
        if (g_layer1 && !entry.directory && entry.sector >= g_layer1) {
            const std::uint32_t end = entry.sector + (entry.size ? (entry.size - 1) / kSector : 0);
            std::fprintf(stderr, "[disc-check] layer 1 file %s: sectors %u to %u, first %016llx, last %016llx\n", path.c_str(), entry.sector, end,
                         static_cast<unsigned long long>(checksum(entry.sector)), static_cast<unsigned long long>(checksum(end)));
        }
}

}

bool ready(std::uint32_t sector, std::uint32_t count) {
    for (const Extra &e : g_extra)
        if (sector >= e.first && sector < e.first + e.count) return true;
    return !g_probe || g_probe(static_cast<std::uint64_t>(sector) * kSector, static_cast<std::size_t>(count) * kSector);
}

std::optional<Entry> find(const std::string &raw) {
    std::string path = raw;
    const auto colon = path.find(':');
    if (colon != std::string::npos) path = path.substr(colon + 1);
    std::replace(path.begin(), path.end(), '\\', '/');
    const auto semi = path.find(';');
    if (semi != std::string::npos) path = path.substr(0, semi);
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    auto it = g_index.find(upper(path));
    if (it == g_index.end()) return std::nullopt;
    {   // (H169, the toolkit's fault injection) PS2_FAULT_MISSING_FILE=<part of a name>: the disc's files whose path has it are not there.
        static const std::string gone = [] { const char *v = std::getenv("PS2_FAULT_MISSING_FILE"); return upper(v ? v : ""); }();
        if (!gone.empty() && upper(path).find(gone) != std::string::npos) {
            static int said = 0;
            if (said++ < 20) std::fprintf(stderr, "[fault] PS2_FAULT_MISSING_FILE: %s is not there (a test)\n", path.c_str());
            return std::nullopt;
        }
    }
    return it->second;
}

std::uint32_t layer1_start() { return g_layer1; }
std::uint64_t sector_count() { return g_size / kSector; }

std::uint32_t add_file(const std::string &path, std::uint32_t *bytes) {
    for (const Extra &e : g_extra)
        if (e.path == path) {
            if (bytes) *bytes = static_cast<std::uint32_t>(e.data.size());
            return e.first;
        }
    std::FILE *f = os::open(path, "rb");
    if (!f) return 0;
    Extra e{path, 0, 0, {}};
    std::uint8_t chunk[1 << 16];
    for (std::size_t got; (got = std::fread(chunk, 1, sizeof chunk, f)) > 0;) e.data.insert(e.data.end(), chunk, chunk + got);
    std::fclose(f);
    if (e.data.empty()) return 0;
    // (a gap of 1024 sectors after the image, then each file after the last: never a sector the image has)
    e.first = g_extra.empty() ? static_cast<std::uint32_t>((g_size + kSector - 1) / kSector) + 1024u : g_extra.back().first + g_extra.back().count + 16u;
    e.count = static_cast<std::uint32_t>((e.data.size() + kSector - 1) / kSector);
    if (bytes) *bytes = static_cast<std::uint32_t>(e.data.size());
    std::fprintf(stderr, "[disc] %s added at sector %u (%u sectors)\n", path.c_str(), e.first, e.count);
    g_extra.push_back(std::move(e));
    return g_extra.back().first;
}

}
