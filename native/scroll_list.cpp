// The game's scrolling menu list on a screen of ours (H164): scroll_list.hpp says what it is and how a screen uses it.
//
// The game's class (both builds the same code; beta / release): tScrollingMenuList 0x38 - ScreenHash +0, Elements +4 (a bTList of
// tMenuAnimElement), TopOfVisibleArea +0xC, BottomOfVisibleArea +0x10 (floats: the y of the top and bottom objects given to the constructor),
// CurrentMask +0x14, ArrowAnimator +0x18, UpArrow +0x28, DownArrow +0x2C, ClipPoly +0x30 (hashes), NumMenuItemsToScroll +0x34 (the game's
// arrows show only over 7). tMenuAnimElement 0x40 (bMalloc'd by AddObject): Next +0, Prev +4, SavedY +8, YAnim +0xC (tCubic1D: Val +0,
// dVal +4, ValDesired +8, .. so the aim is the element's +0x14), Obj +0x3C. AddObject also sets the object's ClipToPoly (+0x4C; a text gets
// FormatOptions 0x10 with it: without that bit FlailerRenderManager does not clip a text). The destructor frees the elements and each puts
// its object back at SavedY.
// Our block a slot (modern_memory.hpp kScrollLists, 0x200): the list +0, then the copies of the clip region, the up and the down arrow
// (FlailerBitmapChunk 0x90 each) from +0x50.

#include "scroll_list.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_memory.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>

#include <sys/stat.h>

namespace native::scroll_list {

namespace {

constexpr std::uint32_t kAudioScreen = 0xE116761Cu;  // the Audio page: it has the three objects
constexpr std::uint32_t kSlotSize = 0x200u, kObjects = 0x50u, kBitmap = 0x90u;
static_assert(kSlots * kSlotSize <= native::modern_memory::kScrollListsSize && kObjects + 3u * kBitmap <= kSlotSize);
constexpr std::uint32_t kPart[3] = {kClipRegion, kUpArrow, kDownArrow};
constexpr const char *kPartName[3] = {"SCROLLING_MENU_CLIP_REG", "UP_ARROW", "DOWN_ARROW"};

struct List {
    bool open = false;
    std::uint32_t screen = 0;
    std::vector<std::uint32_t> rows;
    float top = 0, bottom = 0;         // the places as opened
    float clip_y = 0, clip_scale = 0;  // the clip region as opened (its y, its ScaleY)
} g[kSlots];

bool logging() {
    static const bool v = [] { const char *e = std::getenv("NFS_SCROLL_LOG"); return e && *e == '1'; }();
    return v;
}
// ---- the looks file ----
struct Tune {
    std::string path;
    bool asked = false;
    long long stamp = -1;  // the file's modification time as read (-1: never)
    std::chrono::steady_clock::time_point looked{};
    std::map<std::string, std::string> values;
} g_tune;
long long file_stamp(const std::string &path) {
    struct stat st;
    if (path.empty() || ::stat(path.c_str(), &st) != 0) return -1;
#ifdef __APPLE__
    return static_cast<long long>(st.st_mtimespec.tv_sec) * 1000000000ll + st.st_mtimespec.tv_nsec;  // (the Mac's name for it)
#elif defined(_WIN32)
    return static_cast<long long>(st.st_mtime) * 1000000000ll;
#else
    return static_cast<long long>(st.st_mtim.tv_sec) * 1000000000ll + st.st_mtim.tv_nsec;
#endif
}
void tune_read() {
    g_tune.values.clear();
    g_tune.stamp = file_stamp(g_tune.path);
    std::FILE *f = g_tune.stamp < 0 ? nullptr : std::fopen(g_tune.path.c_str(), "r");
    if (!f) return;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        std::string s(line);
        if (const std::size_t hash = s.find('#'); hash != std::string::npos) s.erase(hash);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
        const std::size_t from = s.find_first_not_of(" \t");
        if (from == std::string::npos) continue;
        const std::size_t end = s.find_first_of(" \t", from), value = end == std::string::npos ? end : s.find_first_not_of(" \t", end);
        if (value == std::string::npos) continue;
        g_tune.values[s.substr(from, end - from)] = s.substr(value);
    }
    std::fclose(f);
    std::fprintf(stderr, "[scroll] the looks file %s: %d keys\n", g_tune.path.c_str(), static_cast<int>(g_tune.values.size()));
}
void tune_ready() {
    if (g_tune.asked) return;
    g_tune.asked = true;
    if (const char *e = std::getenv("NFS_SCROLL_FILE"); e && *e) g_tune.path = e, tune_read();
}
std::uint32_t tune_hash(const char *key, std::uint32_t fallback) {
    tune_ready();
    const auto it = g_tune.values.find(key);
    return it == g_tune.values.end() ? fallback : static_cast<std::uint32_t>(std::strtoul(it->second.c_str(), nullptr, 0));
}

std::uint32_t block(int slot) { return native::modern_memory::kScrollLists + static_cast<std::uint32_t>(slot) * kSlotSize; }
std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        int r = 4;
        for (std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        ps2::call(c, fn, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}
float rdf(std::uint32_t at) { return std::bit_cast<float>(ps2::ld32(at)); }
void wrf(std::uint32_t at, float v) { ps2::st32(at, std::bit_cast<std::uint32_t>(v)); }
// the screen's object of that name (its ObjectList +0x20), 0: none
std::uint32_t find(std::uint32_t screen_chunk, std::uint32_t hash) {
    const std::uint32_t head = screen_chunk + 0x20u;
    std::uint32_t n = 0;
    for (std::uint32_t o = ps2::ld32(head); o && o != head && n < 2048u; o = ps2::ld32(o), ++n)
        if (ps2::ld32(o + 0x08u) == hash) return o;
    return 0;
}
// the list's element of that object, 0: none
std::uint32_t element(int slot, std::uint32_t object) {
    const std::uint32_t head = block(slot) + 4u;
    std::uint32_t n = 0;
    for (std::uint32_t e = ps2::ld32(head); e && e != head && n < 1024u; e = ps2::ld32(e), ++n) {
        const std::uint32_t o = ps2::ld32(e + 0x3Cu);
        if (o && ps2::ld32(o + 0x08u) == object) return e;
    }
    return 0;
}

// The clip region and the two arrows on the screen: its own, or copies of the Audio page's at the end of its object list, placed by `look`.
void parts(ps2::Cpu &c, int slot, std::uint32_t screen_chunk, const Look &look) {
    const std::uint32_t audio = call(c, game::FindFlailerScreen, {tune_hash("scroll.source_screen", kAudioScreen)});
    static constexpr const char *kSourceKey[3] = {"scroll.clip_region", "scroll.up_arrow", "scroll.down_arrow"};
    for (int i = 0; i < 3; ++i) {
        const std::uint32_t ours = block(slot) + kObjects + static_cast<std::uint32_t>(i) * kBitmap, has = find(screen_chunk, kPart[i]);
        if (has && has != ours) continue;  // the screen's own
        if (!has) {
            const std::uint32_t from = audio ? find(audio, tune_hash(kSourceKey[i], kPart[i])) : 0u;
            if (!from || ps2::ld8(from + 0x28u) != 2u) {  // (ObjectType: a bitmap)
                std::fprintf(stderr, "[scroll] list %d: the Audio page's %s is not loaded: the screen %08X goes without\n", slot, kPartName[i], ps2::ld32(screen_chunk + 0x14u));
                continue;
            }
            for (std::uint32_t k = 0; k < kBitmap; ++k) ps2::st8(ours + k, ps2::ld8(from + k));
            ps2::st32(ours + 0x08u, kPart[i]);  // (a source of another name: the list's name all the same)
            ps2::st32(ours + 0x2Cu, 0);  // pFlailerStrip: its own
            ps2::st32(ours + 0x4Cu, 0);  // ClipToPoly
            const std::uint32_t head = screen_chunk + 0x20u, last = ps2::ld32(head + 4u);
            ps2::st32(ours, head), ps2::st32(ours + 4u, last);
            ps2::st32(last, ours), ps2::st32(head + 4u, ours);
            ps2::st16(screen_chunk + 0x1Cu, static_cast<std::uint16_t>(guest::rd<std::int16_t>(screen_chunk + 0x1Cu) + 1));  // NumObjects
            if (logging()) std::fprintf(stderr, "[scroll] list %d: %s copied from the Audio page\n", slot, kPartName[i]);
        }
        if (i == 0) {
            wrf(ours + 0x30u, look.clip_x), wrf(ours + 0x34u, look.clip_y);
            wrf(ours + 0x38u, look.clip_w / 16.0f), wrf(ours + 0x3Cu, look.clip_h / 16.0f);  // (its picture is 16 x 16)
        } else {
            wrf(ours + 0x30u, look.arrow_x), wrf(ours + 0x34u, i == 1 ? look.up_y : look.down_y);
            ps2::st8(ours + 0x2Au, static_cast<std::uint8_t>(tune("scroll.arrow_layer", static_cast<float>(ps2::ld8(ours + 0x2Au)))));  // Z
        }
        ps2::st8(ours + 0x29u, 0);  // Visible (the region: never drawn, only measured; the arrows: by the rows)
        ps2::st8(ours + 0x2Bu, 1);  // DirtyFlag
    }
}

// the arrows by the rows: one aims above the top place / below the bottom place
void arrows(ps2::Cpu &c, int slot) {
    const List &l = g[slot];
    const float top = rdf(block(slot) + 0x0Cu), bottom = rdf(block(slot) + 0x10u);
    bool up = false, down = false;
    for (const std::uint32_t row : l.rows)
        if (const std::uint32_t e = element(slot, row)) {
            const float y = rdf(e + 0x14u);
            up = up || y < top - 0.5f, down = down || y > bottom + 0.5f;
        }
    call(c, game::FlailerSetVisibility, {l.screen, kUpArrow, up ? 1u : 0u});
    call(c, game::FlailerSetVisibility, {l.screen, kDownArrow, down ? 1u : 0u});
}

}  // namespace

bool is_open(int slot) { return slot >= 0 && slot < kSlots && g[slot].open; }

bool open(ps2::Cpu &c, int slot, const Setup &s) {
    if (slot < 0 || slot >= kSlots) return false;
    List &l = g[slot];
    if (l.open) std::fprintf(stderr, "[scroll] list %d was left open (screen %08X): forgotten\n", slot, l.screen), l.open = false;
    const std::uint32_t chunk = call(c, game::FindFlailerScreen, {s.screen});
    if (!chunk) return false;
    parts(c, slot, chunk, s.look);
    const std::uint32_t list = block(slot);
    for (std::uint32_t k = 0; k < 0x38u; k += 4u) ps2::st32(list + k, 0);
    call(c, game::tScrollingMenuList_ctor, {list, s.screen, s.top, s.bottom, kUpArrow, kDownArrow, kClipRegion});
    l.open = true, l.screen = s.screen, l.rows = s.rows;
    int added = 0;
    for (const auto *group : {&s.rows, &s.with})
        for (const std::uint32_t o : *group) {
            call(c, game::tScrollingMenuList_AddObject, {list, o});
            added += element(slot, o) ? 1 : 0;
        }
    for (const std::uint32_t hash : s.clipped)  // FlailerObjectChunk::SetClipToPoly (a bitmap's)
        if (const std::uint32_t o = find(chunk, hash)) ps2::st32(o + 0x4Cu, kClipRegion), ps2::st8(o + 0x2Bu, 4);
    ps2::st32(list + 0x34u, static_cast<std::uint32_t>(s.rows.size()));  // NumMenuItemsToScroll
    l.top = rdf(list + 0x0Cu), l.bottom = rdf(list + 0x10u);
    const std::uint32_t clip = find(chunk, kClipRegion);
    l.clip_y = clip ? rdf(clip + 0x34u) : 0.0f, l.clip_scale = clip ? rdf(clip + 0x3Cu) : 0.0f;
    arrows(c, slot);
    std::fprintf(stderr, "[scroll] list %d on the screen %08X: %d rows, %d of %d objects, the places y %.0f .. %.0f\n", slot, s.screen, static_cast<int>(s.rows.size()), added,
                 static_cast<int>(s.rows.size() + s.with.size()), static_cast<double>(l.top), static_cast<double>(l.bottom));
    return true;
}

void event(ps2::Cpu &c, int slot, std::uint32_t msg, std::uint32_t data) {
    if (!is_open(slot)) return;
    call(c, game::tScrollingMenuList_HandleEvent, {block(slot), msg, data});
    if (msg == 4u) {
        arrows(c, slot);
        if (logging() && data) std::fprintf(stderr, "[scroll] list %d: item %08X lit, its aim y %.0f\n", slot, ps2::ld32(data), static_cast<double>(aim(slot, ps2::ld32(data))));
    }
}

void close(ps2::Cpu &c, int slot) {
    if (!is_open(slot)) return;
    List &l = g[slot];
    window(c, slot, 0.0f, 0.0f);
    call(c, game::tScrollingMenuList_dtor, {block(slot), 2u});
    call(c, game::FlailerSetVisibility, {l.screen, kUpArrow, 0u});
    call(c, game::FlailerSetVisibility, {l.screen, kDownArrow, 0u});
    l.open = false;
    if (logging()) std::fprintf(stderr, "[scroll] list %d closed\n", slot);
}

void window(ps2::Cpu &c, int slot, float bottom_y, float clip_bottom) {
    if (!is_open(slot)) return;
    const List &l = g[slot];
    wrf(block(slot) + 0x10u, bottom_y > 0.0f ? bottom_y : l.bottom);
    const std::uint32_t chunk = call(c, game::FindFlailerScreen, {l.screen}), clip = chunk ? find(chunk, kClipRegion) : 0u;
    if (!clip) return;
    const float scale = clip_bottom > l.clip_y ? (clip_bottom - l.clip_y) / 16.0f : l.clip_scale;
    if (rdf(clip + 0x3Cu) == scale) return;
    wrf(clip + 0x3Cu, scale), ps2::st8(clip + 0x2Bu, 1);
    // (the objects' strips were cut to the old region: made again)
    const std::uint32_t head = block(slot) + 4u;
    std::uint32_t n = 0;
    for (std::uint32_t e = ps2::ld32(head); e && e != head && n < 1024u; e = ps2::ld32(e), ++n)
        if (const std::uint32_t o = ps2::ld32(e + 0x3Cu)) ps2::st8(o + 0x2Bu, ps2::ld8(o + 0x28u) == 1u ? 5 : 1);
}

void show(ps2::Cpu &c, int slot, std::uint32_t item) {
    if (!is_open(slot)) return;
    call(c, game::tScrollingMenuList_SetCurrentObject, {block(slot), item});
    arrows(c, slot);
}

bool shift(int slot, std::uint32_t object, float dy) {
    if (!is_open(slot)) return false;
    const std::uint32_t e = element(slot, object);
    if (!e) return false;
    wrf(e + 0x0Cu, rdf(e + 0x0Cu) + dy), wrf(e + 0x14u, rdf(e + 0x14u) + dy);
    const std::uint32_t o = ps2::ld32(e + 0x3Cu);
    wrf(o + 0x34u, rdf(o + 0x34u) + dy), ps2::st8(o + 0x2Bu, ps2::ld8(o + 0x28u) == 1u ? 5 : 1);
    return true;
}

float aim(int slot, std::uint32_t object) {
    if (!is_open(slot)) return 0.0f;
    const std::uint32_t e = element(slot, object);
    return e ? rdf(e + 0x14u) : 0.0f;
}

float tune(const char *key, float fallback) {
    tune_ready();
    const auto it = g_tune.values.find(key);
    if (it == g_tune.values.end()) return fallback;
    char *end = nullptr;
    const float v = std::strtof(it->second.c_str(), &end);
    return end == it->second.c_str() ? fallback : v;
}
std::string tune_text(const char *key, const std::string &fallback) {
    tune_ready();
    const auto it = g_tune.values.find(key);
    return it == g_tune.values.end() ? fallback : it->second;
}
bool tune_changed() {
    tune_ready();
    if (g_tune.path.empty()) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_tune.looked < std::chrono::seconds(1)) return false;
    g_tune.looked = now;
    if (file_stamp(g_tune.path) == g_tune.stamp) return false;
    tune_read();
    return true;
}

}  // namespace native::scroll_list
