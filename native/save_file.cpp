// The port's own save file (save_file.hpp; SAVE_SYSTEM_PLAN.md section 3).
//
// The file: "NFSSAVE1", u32 version, u32 chunks; per chunk a 4-letter tag, u32 version of its contents, u32 bytes, u32 CRC-32, the bytes; last "END!" and the
// CRC-32 of everything before it. Little-endian.
//
// The game's card, and the slot behind it (S2): the game's MemcardTester does five things with its card file system object - Verify (is there a card), Check (is
// there a save), Load, Save, Format - each started, then polled. They are answered here from the slot: the screens, their questions and their times stay the
// game's. Save: Fred's bytes exactly as SavegameData::SetupForSave makes them, with every feature's part of the same moment; a thread writes the file (this
// file's write_safely) and the tester stays busy until it is done, so a write that failed is told as the game tells it.
// MemcardTester::OverwriteFred (the game takes a loaded save): the features take theirs again from the slot.
//
// Autosave (S5): the game asks ShouldAutoSave once its end-of-race menu is left; we save there and answer no, so its screen does not come. Ours: leaving the car
// select, leaving a settings page, leaving Options, the end of the program. The same thread writes; the key turns in the corner (save_key.cpp).
//
// Original: Fred only; the slot's other parts stay in the file as they are.
// Replays: a recording made with the slot has a copy of it beside its card copy (<card>.nfsave) and plays through the same answers, writing nothing; one
// without (older ones, the oracles) plays through the emulated card, as it was recorded. NFS_SAVES=0: the emulated card, always (the checks).

#include "save_file.hpp"

#include "advanced_options.hpp"
#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "players.hpp"
#include "ps2_card.hpp"
#include "save_key.hpp"

#include "ps2/memory.hpp"
#include "ps2/generated.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace native::save_file {

namespace fs = std::filesystem;

namespace {

constexpr char kMagic[] = "NFSSAVE1", kEnd[] = "END!";
constexpr std::uint32_t kVersion = 1, kMaxChunks = 256, kMaxBytes = 64u << 20;
constexpr int kSlots = 4, kBackups = 3;

void put32(Bytes &b, std::uint32_t v) {
    for (int k = 0; k < 4; ++k) b.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
}
std::uint32_t get32(const Bytes &b, std::size_t at) {
    return b[at] | static_cast<std::uint32_t>(b[at + 1]) << 8 | static_cast<std::uint32_t>(b[at + 2]) << 16 | static_cast<std::uint32_t>(b[at + 3]) << 24;
}
std::uint32_t crc(const std::uint8_t *p, std::size_t n) { return static_cast<std::uint32_t>(::crc32(::crc32(0, nullptr, 0), p, static_cast<uInt>(n))); }

std::optional<Bytes> read_file(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return std::nullopt;
    return Bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool write_to_disk(const std::string &path, const Bytes &b) {
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(b.data(), 1, b.size(), f) == b.size();
    ok = std::fflush(f) == 0 && ok;
#ifdef _WIN32
    ok = _commit(_fileno(f)) == 0 && ok;
#else
    ok = fsync(fileno(f)) == 0 && ok;
#endif
    return std::fclose(f) == 0 && ok;
}

// a rename is kept through a power cut once its folder is on the disk
void folder_to_disk(const fs::path &folder) {
#ifndef _WIN32
    const int fd = ::open(folder.empty() ? "." : folder.c_str(), O_RDONLY);
    if (fd >= 0) (void)::fsync(fd), ::close(fd);
#else
    (void)folder;
#endif
}

}  // namespace

Bytes pack(const Contents &c) {
    Bytes b(kMagic, kMagic + 8);
    put32(b, kVersion), put32(b, static_cast<std::uint32_t>(c.chunks.size()));
    for (const auto &[tag, data] : c.chunks) {
        for (std::size_t k = 0; k < 4; ++k) b.push_back(static_cast<std::uint8_t>(k < tag.size() ? tag[k] : ' '));
        put32(b, 1), put32(b, static_cast<std::uint32_t>(data.size())), put32(b, crc(data.data(), data.size()));
        b.insert(b.end(), data.begin(), data.end());
    }
    const std::uint32_t whole = crc(b.data(), b.size());
    b.insert(b.end(), kEnd, kEnd + 4);
    put32(b, whole);
    return b;
}

bool unpack(const Bytes &b, Contents &c, std::string *why) {
    const auto bad = [&](const char *w) { if (why) *why = w; return false; };
    c.chunks.clear();
    if (b.size() < 24 || std::memcmp(b.data(), kMagic, 8) != 0) return bad("not a save file");
    if (get32(b, 8) > kVersion) return bad("made by a newer version");
    if (std::memcmp(&b[b.size() - 8], kEnd, 4) != 0) return bad("cut short");
    if (get32(b, b.size() - 4) != crc(b.data(), b.size() - 8)) return bad("damaged");
    const std::uint32_t n = get32(b, 12);
    std::size_t at = 16;
    const std::size_t end = b.size() - 8;
    if (n > kMaxChunks) return bad("damaged");
    for (std::uint32_t k = 0; k < n; ++k) {
        if (at + 16 > end) return bad("damaged");
        const std::string tag(reinterpret_cast<const char *>(&b[at]), 4);
        const std::uint32_t size = get32(b, at + 8), sum = get32(b, at + 12);
        at += 16;
        if (size > kMaxBytes || size > end - at || sum != crc(b.data() + at, size)) return bad("damaged");
        c.chunks[tag].assign(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + size));
        at += size;
    }
    return at == end || bad("damaged");
}

bool read_best(const std::string &path, Contents &c, std::string *from) {
    for (int k = 0; k <= kBackups; ++k) {
        const std::string p = k ? path + ".bak" + std::to_string(k) : path;
        const std::optional<Bytes> b = read_file(p);
        if (!b) continue;
        std::string why;
        if (unpack(*b, c, &why)) {
            if (from) *from = p;
            return true;
        }
        std::fprintf(stderr, "[save] %s: %s\n", p.c_str(), why.c_str());
        // (kept for a look, and out of the way: the next save would make it .bak1 and push a good one out)
        std::error_code ec;
        fs::rename(p, p + ".damaged", ec);
    }
    c.chunks.clear();
    return false;
}

bool write_safely(const std::string &path, const Contents &c, std::string *why) {
    const auto bad = [&](const std::string &w) { if (why) *why = w; return false; };
    std::error_code ec;
    const fs::path folder = fs::path(path).parent_path();
    if (!folder.empty()) fs::create_directories(folder, ec);
    const std::string tmp = path + ".tmp";
    if (!write_to_disk(tmp, pack(c))) {
        fs::remove(tmp, ec);
        return bad("cannot write " + tmp);
    }
    // the backups: the one in use stays in its place until the new one takes it (a second name for it, else a copy)
    if (fs::exists(path, ec)) {
        for (int k = kBackups; k > 1; --k) fs::rename(path + ".bak" + std::to_string(k - 1), path + ".bak" + std::to_string(k), ec);
        fs::remove(path + ".bak1", ec);
        fs::create_hard_link(path, path + ".bak1", ec);
        if (ec) fs::copy_file(path, path + ".bak1", fs::copy_options::overwrite_existing, ec);
    }
    ec.clear();
    fs::rename(tmp, path, ec);
    if (ec) return bad("cannot put " + tmp + " in place: " + ec.message());
    folder_to_disk(folder);
    return true;
}

namespace {

struct Feature {
    std::string tag;
    std::function<std::optional<Bytes>()> make;
    std::function<void()> restore;
};
std::vector<Feature> &features() {  // (a function's static: filled by static initialisers)
    static std::vector<Feature> f;
    return f;
}

constexpr std::uint32_t kFredSize = 0x114E0u, kChecksum = kFredSize - 4u;  // (the release's FrontendDatabase; its Checksum is the last word)
// the game's folder on a memory card: the US game's, then the other regions' (D10: Europe, Korea, Asia - the same save, the same program)
constexpr const char *kGameFolders[] = {"BASLUS-20362HP2", "BESLES-50731HP2", "BKSLPM-67527HP2", "BISLPM-65181HP2"};
// MemcardTester: +0 its cDBFileSys, +8 busy, +0x10 its SavegameData (+0: the Fred it loads into). cDBFileSys: +292 the last error, +1460 the file exists
constexpr std::uint32_t kBusy = 8, kData = 0x10, kError = 292, kExists = 1460;
enum Error : std::uint32_t { kOk = 0, kFailed = 3, kNoFile = 5 };

std::mutex g_lock;  // the slot's contents (the program's end can come from another thread)
Contents g_now;     // the slot as on the disk (or on its way there)
bool g_read = false;
bool g_ours = false;  // the save in this slot is the one being played: loaded from it or saved into it
int g_slot = 0;
std::uint32_t g_loading = 0;
std::atomic<std::int64_t> g_stamp{0};  // when the slot's file was last written, as we read or wrote it (another time: someone else's, the import page's)
std::int64_t stamp_of(const std::string &path) {
    std::error_code ec;
    const auto t = fs::last_write_time(path, ec);
    return ec ? 0 : static_cast<std::int64_t>(t.time_since_epoch().count());
}

bool replaying() { return !ps2::g_options.replay_path.empty(); }
std::string replay_slot() { return ps2::g_options.memcard_path + ".nfsave"; }
// a folder that can be written into (made when it is not there)
bool writable(const fs::path &dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path probe = dir / ".write_test";
    const bool ok = write_to_disk(probe.string(), {});
    fs::remove(probe, ec);
    return ok;
}
// where the saves live (S4): --save-dir / NFS_SAVE_DIR; else saves/ beside the memory card's file - the game's folder on a PC, the title's own data folder on the
// console, a test's own folder with its own card; when that cannot be written (a read-only install), the user's own folder for such things
const fs::path &folder() {
    static const fs::path dir = [] {
        if (const char *e = std::getenv("NFS_SAVE_DIR"); e && *e) return fs::path(e);
        const fs::path beside = fs::path(ps2::g_options.memcard_path).parent_path() / "saves";
        if (writable(beside)) return beside;
        const auto env = [](const char *n) { const char *v = std::getenv(n); return v && *v ? fs::path(v) : fs::path(); };
#if defined(_WIN32)
        fs::path mine = env("APPDATA");
#elif defined(__APPLE__)
        fs::path mine = env("HOME");
        if (!mine.empty()) mine = mine / "Library" / "Application Support";
#else
        fs::path mine = env("XDG_DATA_HOME");
        if (mine.empty() && !env("HOME").empty()) mine = env("HOME") / ".local" / "share";
#endif
        if (mine.empty() || !writable(mine / "nfshp2" / "saves")) return beside;
        std::fprintf(stderr, "[save] %s cannot be written: the saves are in %s\n", beside.string().c_str(), (mine / "nfshp2" / "saves").string().c_str());
        return mine / "nfshp2" / "saves";
    }();
    return dir;
}
std::string path_of(int n) { return (folder() / ("profile" + std::to_string(n) + ".nfsave")).string(); }

std::uint32_t word(const Bytes &b, std::size_t at) { return get32(b, at); }
// as FrontendDatabase::CalculateChecksum: the sum of every word before it
std::uint32_t fred_sum(const Bytes &b) {
    std::uint32_t sum = 0;
    for (std::size_t k = 0; k < kChecksum; k += 4) sum += word(b, k);
    return sum;
}
bool good_fred(const Bytes &b) { return b.size() == kFredSize && word(b, 0) == kFredSize && word(b, kChecksum) == fred_sum(b); }

// (once) the save on the memory card file this port wrote before: into an empty slot 1; the card file is not written any more and stays as it is
void take_old_card() {
    const std::optional<Bytes> card = read_file(ps2::g_options.memcard_path);
    if (!card) return;
    for (const char *name : kGameFolders) {
        const std::optional<Bytes> fred = native::ps2_card::file_of_size(*card, name, kFredSize);
        if (!fred || !good_fred(*fred)) continue;
        g_now.chunks["FRED"] = *fred;
        std::fprintf(stderr, "[save] slot 1 is empty: the save %s on %s is taken (the card file stays as it is)\n", name, ps2::g_options.memcard_path.c_str());
        return;
    }
}

void read_slot() {  // (g_lock held)
    if (g_read) return;
    g_read = true;
    g_now = {};
    if (!on()) return;
    std::string from;
    const std::string path = replaying() ? replay_slot() : path_of(slot());
    g_stamp = stamp_of(path);
    if (read_best(path, g_now, &from)) std::fprintf(stderr, "[save] slot %d: %s (%zu parts)%s\n", slot(), from.c_str(), g_now.chunks.size(), from == path ? "" : " - THE LAST SAVE WAS DAMAGED, this is the one before it");
    else if (!replaying() && slot() == 1 && !ps2::g_options.memcard_path.empty()) take_old_card();
}

// --- the writing thread ---
struct Writer {
    std::mutex lock;
    std::condition_variable wake, idle;
    std::optional<std::pair<std::string, Contents>> job;  // the newest one waiting
    bool writing = false, ok = true, started = false;
};
Writer &writer() {
    static Writer *w = new Writer;  // (never destroyed: the thread lives to the process's end)
    return *w;
}
void write_jobs() {
    Writer &w = writer();
    std::unique_lock<std::mutex> hold(w.lock);
    for (;;) {
        w.wake.wait(hold, [&] { return w.job.has_value(); });
        const auto job = std::move(*w.job);
        w.job.reset(), w.writing = true;
        hold.unlock();
        std::string why;
        const bool ok = write_safely(job.first, job.second, &why);
        if (ok) g_stamp = stamp_of(job.first);
        if (ok) std::fprintf(stderr, "[save] written: %s (%zu parts)\n", job.first.c_str(), job.second.chunks.size());
        else std::fprintf(stderr, "[save] NOT written: %s\n", why.c_str());
        hold.lock();
        w.ok = ok, w.writing = false;
        w.idle.notify_all();
    }
}
void write_later(const std::string &path, const Contents &c) {
    Writer &w = writer();
    std::lock_guard<std::mutex> hold(w.lock);
    if (!w.started) w.started = true, std::thread(write_jobs).detach();
    w.job.emplace(path, c);
    w.wake.notify_one();
}
bool write_done(bool *ok) {
    Writer &w = writer();
    std::lock_guard<std::mutex> hold(w.lock);
    *ok = w.ok;
    return !w.job && !w.writing;
}
void write_finish() {  // (the program's end; a disk that hangs does not hold it for ever)
    Writer &w = writer();
    std::unique_lock<std::mutex> hold(w.lock);
    w.idle.wait_for(hold, std::chrono::seconds(10), [&] { return !w.job && !w.writing; });
}

// everything that is kept, of this moment: the slot's contents with Fred's bytes (as SetupForSave leaves them: its size first, its checksum last) and the
// features' parts (Modern)
Contents made_now() {
    Bytes fred(kFredSize);
    for (std::uint32_t k = 0; k < kFredSize; k += 4) {
        const std::uint32_t v = k ? ps2::ld32(game::Fred + k) : kFredSize;
        for (int i = 0; i < 4; ++i) fred[k + static_cast<std::uint32_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
    }
    const std::uint32_t sum = fred_sum(fred);
    for (int i = 0; i < 4; ++i) fred[kChecksum + static_cast<std::uint32_t>(i)] = static_cast<std::uint8_t>(sum >> (8 * i));
    std::map<std::string, Bytes> made;
    if (native::modern_mode::on())
        for (const Feature &f : features())
            if (std::optional<Bytes> b = f.make()) made[f.tag] = std::move(*b);
    std::lock_guard<std::mutex> hold(g_lock);
    read_slot();
    Contents c = g_now;
    for (auto &[tag, b] : made) c.chunks[tag] = std::move(b);
    // the old files beside the card are slot 1's: what no feature has asked for this session comes along as it is (the first save into the slot takes everything over)
    static const std::pair<const char *, const char *> kOld[] = {{"EVNT", ".events"}, {"CUST", ".custom"}, {"TREC", ".trackrecords"}, {"ORDR", ".carorder"}};
    if (native::modern_mode::on() && !replaying() && slot() == 1 && !ps2::g_options.memcard_path.empty())
        for (const auto &[tag, side] : kOld) {
            if (c.chunks.count(tag)) continue;
            std::optional<Bytes> b = read_file(ps2::g_options.memcard_path + side);
            if (b && !(b->size() >= 4 && std::memcmp(b->data(), "rim ", 4) == 0)) c.chunks[tag] = std::move(*b);  // (.custom: the rims' lines or the events' bytes)
        }
    c.chunks["FRED"] = std::move(fred);
    return c;
}
// the slot played last is the one the next start loads: saves/last_slot.txt, its number (--save-slot / NFS_SAVE_SLOT goes before it)
void remember_slot() {
    static int written = 0;
    if (replaying() || written == slot()) return;
    written = slot();
    const std::string n = std::to_string(written) + "\n";
    (void)write_to_disk((folder() / "last_slot.txt").string(), Bytes(n.begin(), n.end()));
}
void keep(Contents c) {
    const std::string head = "release\n" + std::to_string(static_cast<long long>(std::time(nullptr))) + "\n";  // (the game build, when: seconds since 1970)
    c.chunks["HEAD"].assign(head.begin(), head.end());
    if (!replaying()) write_later(path_of(slot()), c), native::save_key::show(), remember_slot();
    std::lock_guard<std::mutex> hold(g_lock);
    g_now = std::move(c), g_read = true, g_ours = true;
}

// Fred's Autosave (+4); NFS_AUTOSAVE=1: on whatever it says (tests: a race started without the menus has no save loaded)
bool autosave_on() {
    static const bool test = [] { const char *e = std::getenv("NFS_AUTOSAVE"); return e && *e == '1'; }();
    return test || ps2::ld32(game::Fred + 4u) != 0;
}
void save_if_changed(const char *why, bool race_over = false) {
    if (!on() || replaying() || !autosave_on() || (!race_over && ps2::ld32(game::pCurrentRace) != 0)) return;  // (+4: Autosave)
    {
        std::lock_guard<std::mutex> hold(g_lock);
        read_slot();
        if (bool ok; write_done(&ok) && ok && stamp_of(path_of(slot())) != g_stamp) {  // (a save put there meanwhile: not ours to write over)
            if (g_ours) std::fprintf(stderr, "[save] slot %d has another save in it now: nothing saved by itself until it is loaded or saved over\n", slot());
            g_ours = false, g_read = false;
            return;
        }
        if (!g_ours && g_now.chunks.count("FRED")) return;  // (a save that was not loaded: the player has not said it may go)
    }
    Contents c = made_now();
    {
        std::lock_guard<std::mutex> hold(g_lock);
        if (bool ok; write_done(&ok) && ok && c.chunks == g_now.chunks) return;  // (one that could not be written is tried again)
    }
    std::fprintf(stderr, "[save] autosave (%s)\n", why);
    keep(std::move(c));
}

// --- the game's side ---
std::uint32_t arg(const ps2::Cpu &c, int r) { return c.r[r].w[0]; }
// a tester's operation done: what the game finds in its card object
bool answer(ps2::Cpu &c, std::uint32_t error, bool busy = false) {
    const std::uint32_t tester = arg(c, 4);
    ps2::st32(ps2::ld32(tester) + kError, error);
    ps2::st32(tester + kBusy, busy ? 1u : 0u);
    c.r[2].sd[0] = 1;  // (started)
    return true;
}

bool g_menu_seen = false;  // the main menu was made since the program started
// (the lead, 2026-12-18: the boot's save screens) the big key from the first check on; the load done, 1.5 s more: its "loaded" message, then the movie
bool g_boot_done = false;
void booting(double seconds = 600.0) {
    if (g_menu_seen || g_boot_done || !on() || replaying()) return;
    native::save_key::show_centre_for(seconds);
    if (seconds < 600.0) g_boot_done = true;
}
bool verify(ps2::Cpu &c) { return booting(), on() && answer(c, kOk); }
bool format(ps2::Cpu &c) { return on() && answer(c, kOk); }
bool check(ps2::Cpu &c) {
    booting();
    if (!on()) return false;
    const bool there = filled(slot());
    ps2::st32(ps2::ld32(arg(c, 4)) + kExists, there ? 1u : 0u);
    if (!there) booting(0.5);  // (no save yet: the game's question comes)
    return answer(c, there ? kOk : kNoFile);
}
bool load(ps2::Cpu &c) {
    booting();
    if (!on()) return false;
    Bytes fred;
    {
        std::lock_guard<std::mutex> hold(g_lock);
        g_read = false;  // (as it is on the disk now)
        read_slot();
        if (const auto it = g_now.chunks.find("FRED"); it != g_now.chunks.end()) fred = it->second;
    }
    const std::uint32_t to = ps2::ld32(ps2::ld32(arg(c, 4) + kData));  // SavegameData::mLocalFred
    for (std::uint32_t k = 0; k < kFredSize; ++k) ps2::st8(to + k, k < fred.size() ? fred[k] : 0);  // (a wrong size: the checksum tells the game)
    booting(fred.empty() ? 0.5 : 1.5);
    return answer(c, fred.empty() ? kNoFile : kOk);
}
// the tester stays busy for kWriteTicks ticks, whatever the disk does, so that a replay goes the same way; a write still going on then is waited for
constexpr int kWriteTicks = 30;
int g_ticks = 0;
bool save(ps2::Cpu &c) {
    if (!on()) return false;
    Contents now = made_now();
    const Bytes &fred = now.chunks["FRED"];  // (what SetupForSave writes into Fred itself)
    ps2::st32(game::Fred, kFredSize), ps2::st32(game::Fred + kChecksum, word(fred, kChecksum));
    keep(std::move(now));
    g_ticks = 0;
    return answer(c, kOk, true);
}
// MemcardTester::HandleEvent(this, message, data): a tick (18) while it is busy
bool tester_event(ps2::Cpu &c) {
    if (!on()) return false;
    if (arg(c, 5) != 18 || !ps2::ld32(arg(c, 4) + kBusy) || ++g_ticks < kWriteTicks) return true;
    bool ok = true;
    if (!replaying()) {
        write_finish();
        const bool done = write_done(&ok);
        ok = done && ok;
    }
    return answer(c, ok ? kOk : kFailed);
}
bool free_space(ps2::Cpu &c) {
    if (!on()) return false;
    c.r[2].sd[0] = 0x00FFFFFF;
    return true;
}
// GetSlotForMemcardDevice(device): what the messages call "MEMORY CARD slot n": our slot. (The tester's constructor asks for the emulated card's own)
bool slot_number(ps2::Cpu &c) {
    const std::uint32_t ra = c.r[31].w[0];
    if (!on() || (ra >= game::MemcardTester_ctor && ra < game::MemcardTester_ctor + 0x100u)) return false;
    c.r[2].sd[0] = slot() - 1;
    return true;
}

// MemcardTester::OverwriteFred(this): a save was read and its checksum is right
bool overwrite_fred(ps2::Cpu &c) {
    {
        std::lock_guard<std::mutex> hold(g_lock);
        if (!on()) g_read = false;
        g_ours = on();
        if (on()) remember_slot();
    }
    if (!native::modern_mode::on()) return false;
    g_loading = ps2::ld32(ps2::ld32(arg(c, 4) + kData));
    if (on() && !replaying() && !saved("AUTO", ".autosave")) ps2::st32(g_loading + 4u, 1);  // (a save from before Autosave was on from the start: on, once)
    for (const Feature &f : features()) f.restore();
    g_loading = 0;
    return false;  // (the game's own copies it into Fred)
}

// LoadSaveWrapper::HandleEvent(this, message, data): the memory-card menu (Save, Load, Autosave). +84: 1 saving, 2 loading, 3 / 4 formatting; anything else the
// menu itself (its constructor leaves it unset). L1 / R1 (messages 15 / 16) pick the slot, Left / Right (6 / 7) too - but on the Autosave line, where they are the
// game's: they switch it
bool card_menu(ps2::Cpu &c) {
    if (const int ours = native::advanced::panel_event(c); ours >= 0) return ours == 1;  // the panel is a row's advanced options (advanced_options.cpp)
    if (!on() || replaying()) return false;
    const std::uint32_t msg = arg(c, 5), state = ps2::ld32(arg(c, 4) + 84);
    if (state >= 1 && state <= 4) return false;
    static unsigned full = 0;
    static int wait = 0;
    constexpr std::uint32_t kAutosaveItem = 0x52E039F5u;
    const bool across = (msg == 6 || msg == 7) && ps2::ld32(arg(c, 6)) != kAutosaveItem;
    const int step = msg == 16 || (across && msg == 7) ? 1 : msg == 15 || across ? -1 : 0;
    if (step) {
        set_slot((slot() - 1 + step + kSlots) % kSlots + 1), wait = 0;
        std::fprintf(stderr, "[save] slot %d chosen\n", slot());
    }
    if (msg != 18) return false;
    if (--wait < 0) {
        wait = 30, full = 0;
        for (int n = 1; n <= kSlots; ++n) full |= filled(n) ? 1u << (n - 1) : 0u;
    }
    native::save_key::slots(slot(), full);
    return false;
}

std::atomic<bool> g_race_saved{false};  // the end-of-race menu was left with Autosave on (key_held)
// ShouldAutoSave(): asked when the end-of-race menu is left; its second caller drops a result that does not count first
bool should_autosave(ps2::Cpu &c) {
    if (!on() || replaying() || !autosave_on()) return false;
    if (c.r[31].w[0] == game::EndGameMenu_AskAutosave_ra) {
        const ps2::Cpu saved = c;
        bool dropped;
        {
            ps2::NoUnwind hold;
            c.r[4].sd[0] = static_cast<std::int32_t>(game::TheRaceEvent);
            ps2::call(c, game::RaceEvent_ResultShouldBeDiscarded, 32);
            dropped = c.r[2].w[0] != 0;
        }
        c = saved;
        if (dropped) return false;  // (the game asks the same and saves nothing)
    }
    g_race_saved.store(true);
    save_if_changed("after a race", true);  // (the race is over and its results are in Fred: where the game itself saves)
    c.r[2].sd[0] = 0;
    return true;
}

bool g_options_left = false;  // Options was opened since the main menu was last made
bool main_menu_made(ps2::Cpu &) {
    g_menu_seen = true;
    static bool first = true;
    if (first && native::modern_mode::on() && on() && !replaying() && !filled(slot())) ps2::st32(game::Fred + 4u, 1);  // (no save yet: Autosave starts on)
    first = false;
    if (g_options_left) autosave("Options left");
    g_options_left = false;
    return false;
}
// PushScreenOntoStack(name): the release's settings pages (audio, controllers, names) push its "Autosave" screen when something was changed there with Autosave
// on - with its question each time. Saved instead once the page is gone and Options is there again
bool g_page_left = false;
bool push_screen(ps2::Cpu &c) {
    static const char kName[] = "Autosave";
    if (!on() || replaying()) return false;
    for (std::uint32_t k = 0; k < sizeof kName; ++k)
        if (ps2::ld8(arg(c, 4) + k) != static_cast<std::uint8_t>(kName[k])) return false;
    g_page_left = true;
    return true;
}
bool car_select_closed(ps2::Cpu &) {
    autosave("the car select left");
    if (on() && !replaying() && autosave_on()) native::save_key::show_for(3.0);  // (the lead: back from the car select too)
    return false;
}

// --- the runtime's side ---
void program_ends() {
    if (std::getenv("NFS_SAVE_LOG")) std::fprintf(stderr, "[save] the program ends: slots %d, autosave %u, race %08X, this slot's save played %d\n", on(), ps2::ld32(game::Fred + 4u), ps2::ld32(game::pCurrentRace), g_ours);
    save_if_changed("the end of the program");
}
void copy_for_recording(const char *card_copy) {  // a recording's copy of the card is being made: the slot beside it
    if (!on()) return;
    Contents c;
    {
        std::lock_guard<std::mutex> hold(g_lock);
        read_slot();
        c = g_now;
    }
    std::string why;
    if (!write_to_disk(std::string(card_copy) + ".nfsave", pack(c))) std::fprintf(stderr, "[save] no copy of the slot for the recording\n");
}
// --- the words (the lead, 2026-12-18: "remove the memory card references and replace with save file because it is no longer a PS2") ---
// LANGUAGES/FE_ENGLISH.BIN's ids; a line is changed only while the game's own text for it is the English one (other languages as they are).
// Never more %d than the game's line had (its arguments: the slot, then the KB)
struct Words { std::uint32_t id; const char *english, *ours; };
const Words kWords[] = {
    {0x249F4, "Memory Card (PS2)", "Save File"},
    {0xC3546, "\x82 \x83 Select Memory Card (PS2) function", "\x82 \x83 Select save file function"},
    {0xC3547, "\x86 \x80 Activate Memory Card (PS2) function", "\x86 \x80 Activate save file function"},
    {0x24DE5, "Checking for Memory Card (PS2) in MEMORY CARD slot %d", "Checking save slot %d"},
    {0x24DD9, "Do not remove the Memory Card (PS2) in MEMORY CARD slot %d. Do not turn the power off or reset the console. @ @ Loading game settings.",
     "Do not close the game. @ @ Loading game settings from slot %d."},
    {0x24DDC, "Saving game settings to Memory Card (PS2) in MEMORY CARD slot %d.@Do not remove the Memory Card (PS2) in MEMORY CARD slot %d. Do not turn the power off or reset the console.",
     "Saving game settings to slot %d.@Do not close the game."},
    {0x24DDB, "No saved game settings found on Memory Card (PS2) in MEMORY CARD slot %d", "No saved game settings found in slot %d"},
    {0x24DEC, "Overwrite existing game settings@on Memory Card (PS2)@in MEMORY CARD slot %d?", "Overwrite the game settings@in slot %d?"},
    {0x24DEE, "Current settings will be overwritten by the game settings on the Memory Card (PS2). Continue?",
     "Current settings will be overwritten by the game settings in this slot. Continue?"},
    {0x24DEF, "Create Saved Game on Memory Card (PS2) in MEMORY CARD slot %d?", "Create a save file in slot %d?"},
    {0x24DE4, "Save failed for Memory Card (PS2) in MEMORY CARD slot %d.@Do you want to try again?", "Save failed for slot %d.@Do you want to try again?"},
    {0x24DEA, "Load failed for Memory Card (PS2) in MEMORY CARD slot %d.@Would you like to try again?", "Load failed for slot %d.@Would you like to try again?"},
    {0x24DF0, "Load failed for Memory Card (PS2) in MEMORY CARD slot %d.", "Load failed for slot %d."},
    {0x24DE3, "There is not enough space to save the game on the Memory Card (PS2) in MEMORY CARD slot %d. Need For Speed: Hot Pursuit 2 requires %d KB free. Do you want to try again?",
     "There is not enough disk space to save the game. Do you want to try again?"},
    {0x24DDE, "No Memory Card (PS2) detected in MEMORY CARD slot %d. @ @Would you like to retry?", "No save file found in slot %d. @ @Would you like to retry?"},
    {0x24DE7, "No Memory Card (PS2) detected in MEMORY CARD slot %d.@ Would you like to retry loading?", "No save file found in slot %d.@ Would you like to retry loading?"},
    {0x24DE9, "No Memory Card (PS2) detected in MEMORY CARD slot 1.", "No save file found in slot 1."},
    {0x24DF1, "No Memory Card (PS2) detected in MEMORY CARD slot %d.", "No save file found in slot %d."},
    {0x24DF3, "No Memory Card (PS2) detected in MEMORY CARD slot %d. Need For Speed: Hot Pursuit 2 requires %d KB free. Do you want to try again?",
     "No save file found in slot %d. Do you want to try again?"},
    {0x24DDF, "The Memory Card (PS2) in MEMORY CARD slot %d is unformatted. Would you like to format it?", "The save file in slot %d is damaged. Would you like to start a new one?"},
    {0x24E3D, "The Memory Card (PS2) in MEMORY CARD slot %d is unformatted.", "The save file in slot %d is damaged."},
    {0x24DE0, "Do not remove the Memory Card (PS2) in MEMORY CARD slot %d. @ @ Formatting...", "Do not close the game. @ @ Preparing slot %d..."},
    {0x251C1, "Do not remove the Memory Card (PS2) in MEMORY CARD slot %d. @ @ Unformatting...", "Do not close the game. @ @ Clearing slot %d..."},
    {0x24DE1, "The Memory Card (PS2) in MEMORY CARD slot %d was formatted successfully!", "Slot %d is ready!"},
    {0x24DE2, "Format failed for Memory Card (PS2) in MEMORY CARD slot %d. @ @ Do you want to try again?", "Could not prepare slot %d. @ @ Do you want to try again?"},
    {0x24DE6, "A new Memory Card (PS2) was found in MEMORY CARD slot %d.", "A different save file was found in slot %d."},
    {0x24DE8, "Invalid Memory Card (PS2) @ @ The inserted device in MEMORY CARD slot %d is not a Memory Card (PS2).",
     "Invalid save file @ @ The file in slot %d is not a Hot Pursuit 2 save."},
    {0xDBBAB, "Please insert a controller.", "Please connect a controller."},
    {0xDBBA5, "Please insert@a controller into@controller port %d.", "Please connect@controller %d."},
};
constexpr std::uint32_t kLine = 0x80u;
static_assert(sizeof kWords / sizeof kWords[0] * kLine <= native::modern_memory::kSaveTextsSize);

}  // namespace

bool words_of(std::uint32_t id) {
    if (!on() || !native::modern_mode::on()) return false;
    for (const Words &w : kWords)
        if (w.id == id) return true;
    return false;
}
std::uint32_t words(std::uint32_t id, std::uint32_t game_text) {
    for (std::size_t k = 0; k < sizeof kWords / sizeof kWords[0]; ++k) {
        const Words &w = kWords[k];
        if (w.id != id) continue;
        for (std::uint32_t i = 0;; ++i) {  // the game's text the English one?
            const std::uint8_t ch = game_text ? ps2::ld8(game_text + i) : 1u;
            if (ch != static_cast<std::uint8_t>(w.english[i])) return 0;
            if (!ch) break;
        }
        const std::uint32_t at = native::modern_memory::kSaveTexts + static_cast<std::uint32_t>(k) * kLine;
        for (std::uint32_t i = 0; i < kLine; ++i) {
            const char ch = w.ours[i];
            ps2::st8(at + i, static_cast<std::uint8_t>(ch));
            if (!ch) break;
        }
        return at;
    }
    return 0;
}
namespace {

const bool g_hooked = [] {
    ps2::on_program_end = program_ends;
    ps2::on_card_flush = write_finish;
    ps2::on_card_copy = copy_for_recording;
    return true;
}();

}  // namespace

std::string folder_path() { return folder().string(); }
bool on() {
    static const bool yes = [] {
        if (const char *e = std::getenv("NFS_SAVES"); e && std::strcmp(e, "0") == 0) return false;
        std::error_code ec;
        if (!ps2::g_options.replay_path.empty()) return fs::exists(ps2::g_options.memcard_path + ".nfsave", ec);
        const char *dir = std::getenv("NFS_SAVE_DIR");
        return !ps2::g_options.memcard_path.empty() || (dir && *dir);
    }();
    return yes;
}

void options_opened() {
    if (g_page_left) g_page_left = false, autosave("a settings page left");
    g_options_left = true;
}
void autosave(const char *why) { save_if_changed(why); }
// "AUTO": the save was made with Autosave on from the start, so its own setting counts (the lead lost an evening's times to it being off, 2026-12-18)
const bool g_auto_saved = feature("AUTO", []() -> std::optional<Bytes> { return Bytes{1}; }, [] {});
bool key_held() {
    static bool held = false, loaded = false;
    static int menu = 0;  // pictures of the front end since
    static std::chrono::steady_clock::time_point arrived;
    if (!on() || replaying() || !autosave_on()) return held = false;
    const std::uint32_t state = ps2::ld32(game::CurrentGameFlowState);  // GAMEFLOW_STATE: 3 the front end, 6 a race, the others loading
    static std::uint32_t was = 0;
    if (state != was && std::getenv("NFS_SAVE_LOG")) std::fprintf(stderr, "[save] key: game flow %u -> %u, held %d\n", was, state, held);
    was = state;
    // (the lead, 2026-12-18: not at the finish line - from the end-of-race menu left on, through the loading, to the menu)
    if (g_race_saved.exchange(false)) held = true, loaded = false, menu = 0;
    if (state == 4 || state == 5) loaded = true;
    else if (state == 6 && loaded) held = false;  // (Restart Race: the race is there again)
    else if (state == 3 && held) {
        if (!menu++) arrived = std::chrono::steady_clock::now();
        held = std::chrono::steady_clock::now() - arrived < std::chrono::seconds(4);
    }
    return held;
}
std::uint32_t loading_fred() { return g_loading; }

bool feature(const char *tag, std::function<std::optional<Bytes>()> make, std::function<void()> restore) {
    features().push_back({tag, std::move(make), std::move(restore)});
    return true;
}

std::optional<Bytes> saved(const char *tag, const char *side) {
    {
        std::lock_guard<std::mutex> hold(g_lock);
        read_slot();
        if (const auto it = g_now.chunks.find(tag); it != g_now.chunks.end()) return it->second;
        if (on() && !replaying() && slot() != 1) return std::nullopt;  // (the old files are slot 1's)
    }
    if (!native::modern_mode::on() || ps2::g_options.memcard_path.empty()) return std::nullopt;
    return read_file(ps2::g_options.memcard_path + side);
}

int slot() {
    if (!g_slot) {
        const char *e = std::getenv("NFS_SAVE_SLOT");
        int n = e ? std::atoi(e) : 1;
        if (!e && on() && !replaying())
            if (const std::optional<Bytes> last = read_file((folder() / "last_slot.txt").string()); last && !last->empty()) n = (*last)[0] - '0';
        g_slot = std::clamp(n, 1, kSlots);
    }
    return g_slot;
}
void set_slot(int n) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_slot = std::clamp(n, 1, kSlots), g_read = false, g_ours = false;
}
bool filled(int n) {
    std::lock_guard<std::mutex> hold(g_lock);
    if (n == slot()) return read_slot(), g_now.chunks.count("FRED") != 0;
    std::error_code ec;
    return !replaying() && on() && fs::exists(path_of(n), ec);
}

}  // namespace native::save_file

NFS_NATIVE(game::MemcardTester_Verify_hook, "MemcardTester::Verify", native::save_file::verify);
NFS_NATIVE(game::MemcardTester_Format_hook, "MemcardTester::Format", native::save_file::format);
NFS_NATIVE(game::MemcardTester_CheckForSavegameFile_hook, "MemcardTester::CheckForSavegameFile", native::save_file::check);
NFS_NATIVE(game::MemcardTester_Load_hook, "MemcardTester::Load", native::save_file::load);
NFS_NATIVE(game::MemcardTester_Save_hook, "MemcardTester::Save", native::save_file::save);
NFS_NATIVE(game::MemcardTester_HandleEvent_hook, "MemcardTester::HandleEvent", native::save_file::tester_event);
NFS_NATIVE(game::cDBFileSys_GetFreeSpaceOnDevice_hook, "cDBFileSys::GetFreeSpaceOnDevice", native::save_file::free_space);
NFS_NATIVE(game::GetSlotForMemcardDevice_hook, "GetSlotForMemcardDevice", native::save_file::slot_number);
NFS_NATIVE(game::MemcardTester_OverwriteFred_hook, "MemcardTester::OverwriteFred", native::save_file::overwrite_fred);
NFS_NATIVE(game::LoadSaveWrapper_HandleEvent_hook, "LoadSaveWrapper::HandleEvent", native::save_file::card_menu);
NFS_NATIVE(game::ShouldAutoSave_hook, "ShouldAutoSave", native::save_file::should_autosave);
NFS_NATIVE(game::PushScreenOntoStack_hook, "PushScreenOntoStack", native::save_file::push_screen);
NFS_NATIVE(game::NewMainMenu_made_hook, "NewMainMenu::NewMainMenu", native::save_file::main_menu_made);
NFS_NATIVE(game::CarSelector_closed_hook, "CarSelector::~CarSelector", native::save_file::car_select_closed);
